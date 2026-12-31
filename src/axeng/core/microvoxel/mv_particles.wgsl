// Small loose voxels that only the picture knows about: thrown, falling, bouncing off the volume and shrinking away.
// Each shows the faces of a cube, keyed by the empty voxel it is in and carrying its own material, so it is lit like
// everything else.

struct Particle
{
	position: vec4f,	// w: seconds left
	velocity: vec4f,	// voxels a second; w: seconds over which it shrinks at the end
	info: vec4u,	// material, side in 256ths of a voxel, share of gravity and drag (floats' bits)
};

struct Step
{
	seconds: f32,
	gravity: f32,
	count: u32,
	unused: u32,
};

@group(1) @binding(0) var<storage, read_write> moving: array<Particle>;
@group(1) @binding(1) var<uniform> step: Step;
@group(1) @binding(2) var<storage, read> particles: array<Particle>;

@compute @workgroup_size(64)
fn move_particles(@builtin(global_invocation_id) id: vec3u)
{
	if (id.x >= step.count) { return; }
	var p = moving[id.x];
	if (p.position.w <= 0.0) { return; }
	p.position.w -= step.seconds;
	p.velocity.y -= step.gravity * step.seconds * bitcast<f32>(p.info.z);
	let kept = exp(-bitcast<f32>(p.info.w) * step.seconds);
	p.velocity = vec4f(p.velocity.xyz * kept, p.velocity.w);
	// One axis at a time, so it slides along what it meets.
	let way = p.velocity.xyz * step.seconds;
	var at = p.position.xyz;
	for (var axis = 0; axis < 3; axis++)
	{
		var to = at;
		to[axis] += clamp(way[axis], -8.0, 8.0);
		if (volume_material(vec3i(floor(to))) == 0u) { at = to; continue; }
		p.velocity[axis] *= -0.3;
		if (axis == 1)
		{
			p.velocity.x *= 0.7;
			p.velocity.z *= 0.7;
			if (abs(p.velocity.y) < 12.0) { p.velocity.y = 0.0; }
		}
	}
	p.position = vec4f(at, p.position.w);
	moving[id.x] = p;
}

struct ParticleOut
{
	@builtin(position) position: vec4f,
	@location(0) @interpolate(flat) key: vec2u,
};

@vertex
fn vs_particle(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> ParticleOut
{
	var out: ParticleOut;
	let p = particles[instance];
	let voxel = vec3i(floor(p.position.xyz));
	if (p.position.w <= 0.0 || any(voxel < vec3i(0)) || any(voxel >= vec3i(frame.volume.xyz)))
	{
		out.position = vec4f(0.0, 0.0, -1.0, 1.0);
		return out;
	}
	// The three sides that face the camera.
	let axis = vertex / 6u;
	let corner = vertex % 6u;
	let u = f32(corner == 1u || corner == 2u || corner == 4u) - 0.5;
	let v = f32(corner == 2u || corner == 4u || corner == 5u) - 0.5;
	let up = frame.camera[axis] > p.position[axis];
	var local = vec3f(u, v, 0.0);
	local[2] = select(-0.5, 0.5, up);
	if (axis == 0u) { local = local.zxy; }
	else if (axis == 1u) { local = local.yzx; }
	let side = f32(p.info.y) / 256.0 * clamp(p.position.w / max(p.velocity.w, 1e-3), 0.0, 1.0);
	let offset = p.position.xyz + local * side - frame.camera.xyz;
	let z = dot(offset, frame.forward.xyz);
	out.position = vec4f(dot(offset, frame.right.xyz) / frame.right.w + frame.jitter.x * z,
		dot(offset, frame.up.xyz) / frame.up.w + frame.jitter.y * z, frame.camera.w, z);
	out.key = volume_key(voxel, axis * 2u + select(0u, 1u, up)) | vec2u(0u, p.info.x << 10u);
	return out;
}

@fragment
fn fs_particle(in: ParticleOut) -> @location(0) vec2u { return in.key; }