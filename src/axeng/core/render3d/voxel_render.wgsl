// Voxel quads (ax::voxel::VoxelQuad) pulled from storage and expanded into two triangles each. Follows
// scene_common.wgsl (group 0: the frame).

struct Section
{
	model: mat4x4f,	// voxel coordinates to camera-relative world
	quadOffset: u32,
	pad0: u32,
	pad1: u32,
	pad2: u32,
};

@group(1) @binding(0) var<storage, read> quads: array<vec2u>;
@group(1) @binding(1) var<storage, read> sections: array<Section>;
@group(1) @binding(2) var blockTextures: texture_2d_array<f32>;
@group(1) @binding(3) var blockSampler: sampler;

struct VoxelOut
{
	@builtin(position) position: vec4f,
	@location(0) relative: vec3f,
	@location(1) normal: vec3f,
	@location(2) uv: vec2f,
	@location(3) @interpolate(flat) layer: u32,
	@location(4) ambient: f32,
};

// Corner (u, v) for each of the four corners, in counter-clockwise order seen from the face's normal.
const corners = array<vec2f, 4>(vec2f(0.0, 0.0), vec2f(1.0, 0.0), vec2f(1.0, 1.0), vec2f(0.0, 1.0));
// Triangle corners: split along 0-2, or along 1-3 (chosen so ambient occlusion interpolates without seams).
const splitA = array<u32, 6>(0u, 1u, 2u, 0u, 2u, 3u);
const splitB = array<u32, 6>(1u, 2u, 3u, 1u, 3u, 0u);

// The cascade a shadow pass draws into (group 2, at a dynamic offset).
struct Cascade
{
	viewProjection: mat4x4f,
};
@group(2) @binding(0) var<uniform> cascade: Cascade;

@vertex
fn vs_voxel(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> VoxelOut
{
	var out = expand(vertex, instance);
	out.position = frame.viewProjection * vec4f(out.relative, 1.0);
	return out;
}

@vertex
fn vs_voxel_shadow(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> VoxelOut
{
	var out = expand(vertex, instance);
	out.position = cascade.viewProjection * vec4f(out.relative, 1.0);
	return out;
}

@fragment
fn fs_voxel_shadow(in: VoxelOut)
{
	// Cut-out texels cast no shadow.
	if (textureSampleLevel(blockTextures, blockSampler, in.uv, in.layer, 0.0).a < 0.5) { discard; }
}

fn expand(vertex: u32, instance: u32) -> VoxelOut
{
	let section = sections[instance];
	let quad = quads[section.quadOffset + vertex / 6u];
	let lo = quad.x;
	let hi = quad.y;
	let base = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	let size = vec2f(f32(((lo >> 18u) & 31u) + 1u), f32(((lo >> 23u) & 31u) + 1u));
	let face = (lo >> 28u) & 7u;
	let ambient = hi & 255u;
	let layer = hi >> 8u;

	let axis = face / 2u;
	let positive = (face & 1u) == 0u;
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;

	let ao = vec4f(f32(ambient & 3u), f32((ambient >> 2u) & 3u), f32((ambient >> 4u) & 3u), f32((ambient >> 6u) & 3u));
	let flip = ao.x + ao.z < ao.y + ao.w;
	var slot = vertex % 6u;
	if (!positive)
	{
		// Reverse the winding for faces looking down their axis.
		slot = array<u32, 6>(0u, 2u, 1u, 3u, 5u, 4u)[slot];
	}
	let cornerIndex = select(splitA[slot], splitB[slot], flip);
	let corner = corners[cornerIndex];

	var local = base;
	local[axis] += select(0.0, 1.0, positive);
	local[u] += corner.x * size.x;
	local[v] += corner.y * size.y;

	var normal = vec3f(0.0);
	normal[axis] = select(-1.0, 1.0, positive);

	// Textures run along the world's vertical on side faces.
	var uv: vec2f;
	if (axis == 1u) { uv = local.xz; }
	else if (axis == 0u) { uv = vec2f(local.z, -local.y); }
	else { uv = vec2f(local.x, -local.y); }

	let relative = section.model * vec4f(local, 1.0);
	var out: VoxelOut;
	out.relative = relative.xyz;
	out.normal = normalize((section.model * vec4f(normal, 0.0)).xyz);
	out.uv = uv;
	out.layer = layer;
	out.ambient = ao[cornerIndex] / 3.0;
	return out;
}

fn shade(in: VoxelOut, albedo: vec3f) -> vec3f
{
	let n = normalize(in.normal);
	let sun = frame.sunDirection.xyz;
	let facing = dot(n, sun);
	var direct = max(facing, 0.0);
	if (facing > 0.0) { direct *= sun_visibility(in.relative, n); }
	let occlusion = 0.2 + 0.8 * in.ambient * in.ambient;
	// Sky light from above, a little bounce from below.
	let hemisphere = mix(0.45, 1.0, n.y * 0.5 + 0.5);
	let light = frame.sunColour.rgb * direct * mix(0.55, 1.0, in.ambient) + frame.ambient.rgb * hemisphere * occlusion;
	return apply_fog(albedo * light, in.relative);
}

@fragment
fn fs_voxel_opaque(in: VoxelOut) -> @location(0) vec4f
{
	let albedo = textureSample(blockTextures, blockSampler, in.uv, in.layer);
	// Cut-out faces (leaves) drop their clear texels; opaque textures are solid, so this never removes anything else.
	if (albedo.a < 0.5) { discard; }
	return vec4f(shade(in, albedo.rgb), 1.0);
}

@fragment
fn fs_voxel_translucent(in: VoxelOut) -> @location(0) vec4f
{
	let albedo = textureSample(blockTextures, blockSampler, in.uv, in.layer);
	// Glossy surfaces (water, glass) reflect the sky, more so at grazing angles (Schlick's Fresnel).
	let view = normalize(in.relative);
	var n = normalize(in.normal);
	if (dot(n, view) > 0.0) { n = -n; }
	let fresnel = 0.02 + 0.98 * pow(1.0 - clamp(dot(-view, n), 0.0, 1.0), 5.0);
	let reflected = apply_fog(sky_colour(reflect(view, n)), in.relative);
	let colour = mix(shade(in, albedo.rgb), reflected, fresnel);
	return vec4f(colour, mix(albedo.a, 1.0, fresnel));
}
