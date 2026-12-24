// Voxel quads (ax::voxel::VoxelQuad) pulled from storage and expanded into two triangles each. Follows
// scene_common.wgsl (group 0: the frame), scene_inputs.wgsl (group 2, used by the translucent pipeline only) and
// voxel_section.wgsl.

// struct VoxelMaterial (voxel_renderer.h).
struct Material
{
	surface: vec4f,	// metalness, specular, normal strength, emissive
	clear: vec4f,	// ior, refraction, waves, wave scale
	absorption: vec4f,	// xyz absorption per block, w foam
	scatter: vec4f,	// xyz scattered colour
	relief: vec4f,	// x relief, y bevel (texels), z noise (0..1), w grain (0..1)
	reliefExtra: vec4f,	// x texture strength (0..1), y top layer (-1 self), z side layer (-1 self), w distance (blocks)
};

@group(1) @binding(0) var<storage, read> quads: array<vec2u>;
@group(1) @binding(1) var<storage, read> quadLights: array<vec2u>;
@group(1) @binding(2) var<storage, read> sections: array<Section>;
@group(1) @binding(3) var blockTextures: texture_2d_array<f32>;
@group(1) @binding(4) var materialTextures: texture_2d_array<f32>;
@group(1) @binding(5) var blockSampler: sampler;
@group(1) @binding(6) var smoothSampler: sampler;
@group(1) @binding(7) var<storage, read> materials: array<Material>;
// GPU culling's batches (section, first quad), 64 quads each, every pass's list one after another (voxel_cull.wgsl).
@group(1) @binding(8) var<storage, read> batches: array<vec4u>;	// section, first quad, end quad

struct VoxelOut
{
	// (Invariant: vs_voxel_depth_batched has to come to the very same depths.)
	@builtin(position) @invariant position: vec4f,
	@location(0) relative: vec3f,
	@location(1) @interpolate(flat) normal: vec3f,
	@location(2) uv: vec2f,
	@location(3) @interpolate(flat) layer: u32,
	@location(4) light: vec4f,	// block light rgb, sky light (0..1)
	@location(5) ambient: f32,
	@location(6) current: vec4f,	// unjittered clip positions now and last frame
	@location(7) previous: vec4f,
	@location(8) @interpolate(flat) faceId: u32,	// the quad's face and section, for the texture's u and v directions (tangent_basis)
	@location(9) @interpolate(flat) section: u32,
	@location(10) sway: vec3f,	// how far the wind has moved the surface here (in relative), so patterns can stay on it
};

// Where this point of the surface is in the world before the wind moved it: patterns placed by world position (snow,
// for one) stay on a swaying surface's texels instead of sliding over them.
fn anchored_world(in: VoxelOut) -> vec3f
{
	return in.relative - in.sway + frame.wrapped.xyz;
}

// Corner (u, v) for each of the four corners, in counter-clockwise order seen from the face's normal.
const corners = array<vec2f, 4>(vec2f(0.0, 0.0), vec2f(1.0, 0.0), vec2f(1.0, 1.0), vec2f(0.0, 1.0));
// Triangle corners: split along 0-2, or along 1-3 (chosen so ambient occlusion interpolates without seams).
const splitA = array<u32, 6>(0u, 1u, 2u, 0u, 2u, 3u);
const splitB = array<u32, 6>(1u, 2u, 3u, 1u, 3u, 0u);

// The cascade a shadow pass draws into (group 2, at a dynamic offset; binding 3, clear of the scene inputs' bindings in
// the translucent pipeline's group 2).
struct Cascade
{
	viewProjection: mat4x4f,
};
@group(2) @binding(3) var<uniform> cascade: Cascade;

@vertex
fn vs_voxel(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> VoxelOut
{
	var out = expand(vertex, instance);
	out.position = vec4f(out.current.xy - frame.jitter.xy * out.current.w, out.current.zw);
	return out;
}

@vertex
fn vs_voxel_shadow(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> VoxelOut
{
	var out = expand(vertex, instance);
	out.position = cascade.viewProjection * vec4f(out.relative, 1.0);
	return out;
}

// Lowered quads (a liquid's faces, VoxelQuad::pack_lowered) are one voxel, never sway, and keep in their size and sway
// bits how far each corner is lowered (fifteenths of the voxel, 4 bits a corner in ambient occlusion order).
fn quad_lowered(lo: u32) -> bool
{
	return (lo >> 31u) != 0u;
}

fn quad_size(lo: u32) -> vec2f
{
	return select(vec2f(f32(((lo >> 18u) & 31u) + 1u), f32(((lo >> 23u) & 31u) + 1u)), vec2f(1.0), quad_lowered(lo));
}

fn quad_sway(lo: u32, hi: u32) -> u32
{
	return select((hi >> 24u) & 3u, 0u, quad_lowered(lo));
}

fn corner_inset(lo: u32, hi: u32, corner: u32) -> f32
{
	if (!quad_lowered(lo)) { return 0.0; }
	let insets = ((lo >> 18u) & 0x3FFu) | (((hi >> 28u) & 15u) << 10u) | (((hi >> 24u) & 3u) << 14u);
	return f32((insets >> (corner * 4u)) & 15u) / 15.0;
}

// GPU-culled draws: every 384 vertices are a batch of 64 quads of one section (the draw's first vertex picks the
// pass's list). Returns the section and the vertex within it, or no section for quads past its end.
const no_section = 0xFFFFFFFFu;
fn batched(vertex: u32) -> vec2u
{
	let entry = batches[vertex / 384u];
	let quad = entry.y + (vertex % 384u) / 6u;
	if (quad >= entry.z) { return vec2u(no_section, 0u); }
	return vec2u(entry.x, quad * 6u + vertex % 6u);
}

@vertex
fn vs_voxel_batched(@builtin(vertex_index) vertex: u32) -> VoxelOut
{
	return expand_batched(vertex);
}

fn expand_batched(vertex: u32) -> VoxelOut
{
	let at = batched(vertex);
	var out: VoxelOut;
	if (at.x == no_section)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		return out;
	}
	out = expand(at.y, at.x);
	out.position = vec4f(out.current.xy - frame.jitter.xy * out.current.w, out.current.zw);
	return out;
}

// Solid faces carry nothing from their vertices but which face they are: each pixel works out the rest (voxel_at). There are
// millions of them, many smaller than a pixel, and passing a dozen values from vertex to pixel took far longer than shading.
struct VoxelIdOut
{
	@builtin(position) @invariant position: vec4f,
	@location(0) @interpolate(flat) id: u32,	// the batch, times 64, and the quad within it
};

@vertex
fn vs_voxel_id_batched(@builtin(vertex_index) vertex: u32) -> VoxelIdOut
{
	var out: VoxelIdOut;
	out.position = solid_position(vertex);
	out.id = vertex / 6u;
	return out;
}

// Cut-out faces further off also carry how far the wind has moved them.
struct VoxelSwayIdOut
{
	@builtin(position) position: vec4f,
	@location(0) @interpolate(flat) id: u32,
	@location(1) sway: vec3f,
};

@vertex
fn vs_voxel_sway_id_batched(@builtin(vertex_index) vertex: u32) -> VoxelSwayIdOut
{
	let whole = expand_batched(vertex);
	var out: VoxelSwayIdOut;
	out.position = whole.position;
	out.id = vertex / 6u;
	out.sway = whole.sway;
	return out;
}

// The positions alone, for the depth pre-pass of solid faces out of relief's reach.
@vertex
fn vs_voxel_depth_batched(@builtin(vertex_index) vertex: u32) -> @builtin(position) @invariant vec4f
{
	return solid_position(vertex);
}

// Where a batched solid face's vertex is drawn, in every pass (the shading pass draws where the depth is equal). Solid faces
// do not sway or cross.
fn solid_position(vertex: u32) -> vec4f
{
	let at = batched(vertex);
	if (at.x == no_section) { return vec4f(0.0, 0.0, 2.0, 1.0); }
	let quad = quads[sections[at.x].quadOffset + at.y / 6u];
	let lo = quad.x;
	let hi = quad.y;
	let size = quad_size(lo);
	let face = (lo >> 28u) & 7u;
	let ambient = hi & 255u;
	let axis = face / 2u;
	let positive = (face & 1u) == 0u;
	let flip = (ambient & 3u) + ((ambient >> 4u) & 3u) < ((ambient >> 2u) & 3u) + ((ambient >> 6u) & 3u);
	var slot = at.y % 6u;
	if (!positive) { slot = array<u32, 6>(0u, 2u, 1u, 3u, 5u, 4u)[slot]; }
	let cornerIndex = select(splitA[slot], splitB[slot], flip);
	let corner = corners[cornerIndex];
	var local = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	local[axis] += select(0.0, 1.0, positive);
	local[(axis + 1u) % 3u] += corner.x * size.x;
	local[(axis + 2u) % 3u] += corner.y * size.y;
	local.y -= corner_inset(lo, hi, cornerIndex);
	let relative = sections[at.x].model * vec4f(local, 1.0);
	let current = frame.unjitteredViewProjection * relative;
	return vec4f(current.xy - frame.jitter.xy * current.w, current.zw);
}

struct ShadowCutoutOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
	@location(1) @interpolate(flat) layer: u32,
};

// How many of a section's voxels a texture spans (1, or more for fine meshes).
fn texture_span(section: Section) -> f32
{
	return f32(1u << ((section.flags >> 8u) & 15u));
}

// Lean vertex expansion for shadow passes: only computes world position (plus uv/layer when alpha-testing cutouts),
// skipping quadLights, normals, AO, previousModel, and motion clip transforms.
fn expand_shadow_cutout(vertex: u32, instance: u32) -> ShadowCutoutOut
{
	let section = sections[instance];
	let index = section.quadOffset + vertex / 6u;
	let quad = quads[index];
	let lo = quad.x;
	let hi = quad.y;
	let base = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	let size = quad_size(lo);
	let face = (lo >> 28u) & 7u;
	let layer = (hi >> 8u) & 0xFFFFu;
	let swayClass = quad_sway(lo, hi);
	let axis = face / 2u;
	let positive = (face & 1u) == 0u;
	let isCross = face >= 6u;
	let cornerIndex = splitA[vertex % 6u];
	let corner = corners[cornerIndex];

	var local = base;
	var uv: vec2f;
	if (isCross)
	{
		local.x += select(corner.x, 1.0 - corner.x, face == 7u);
		local.z += corner.x;
		local.y += corner.y;
		uv = vec2f(corner.x, -local.y);
	}
	else
	{
		let u = (axis + 1u) % 3u;
		let v = (axis + 2u) % 3u;
		local[axis] += select(0.0, 1.0, positive);
		local[u] += corner.x * size.x;
		local[v] += corner.y * size.y;
		local.y -= corner_inset(lo, hi, cornerIndex);
		if (axis == 1u) { uv = local.xz; }
		else if (axis == 0u) { uv = vec2f(local.z, -local.y); }
		else { uv = vec2f(local.x, -local.y); }
	}
	uv /= texture_span(section);
	var relative = (section.model * vec4f(local, 1.0)).xyz;
	if (swayClass != 0u && frame.wind.w > 0.5 && (section.flags & 2u) == 0u)
	{
		let fade = 1.0 - smoothstep(64.0, 96.0, length(relative));
		if (fade > 0.0)
		{
			let world = relative + frame.wrapped.xyz;
			let height = clamp(local.y - base.y, 0.0, 1.0);
			relative += sway_offset(world, frame.time.x, height, swayClass) * fade;
		}
	}
	var out: ShadowCutoutOut;
	out.position = cascade.viewProjection * vec4f(relative, 1.0);
	out.uv = uv;
	out.layer = layer;
	return out;
}

@vertex
fn vs_voxel_shadow_solid_batched(@builtin(vertex_index) vertex: u32) -> @builtin(position) vec4f
{
	let at = batched(vertex);
	if (at.x == no_section) { return vec4f(0.0, 0.0, 2.0, 1.0); }
	let section = sections[at.x];
	let index = section.quadOffset + at.y / 6u;
	let quad = quads[index];
	let lo = quad.x;
	let base = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	let size = quad_size(lo);
	let face = (lo >> 28u) & 7u;
	let cornerIndex = splitA[at.y % 6u];
	let corner = corners[cornerIndex];
	var local = base;
	if (face >= 6u)
	{
		local.x += select(corner.x, 1.0 - corner.x, face == 7u);
		local.z += corner.x;
		local.y += corner.y;
	}
	else
	{
		let axis = face / 2u;
		let u = (axis + 1u) % 3u;
		let v = (axis + 2u) % 3u;
		local[axis] += select(0.0, 1.0, (face & 1u) == 0u);
		local[u] += corner.x * size.x;
		local[v] += corner.y * size.y;
		local.y -= corner_inset(lo, quad.y, cornerIndex);
	}
	let relative = section.model * vec4f(local, 1.0);
	return cascade.viewProjection * relative;
}

@vertex
fn vs_voxel_shadow_batched(@builtin(vertex_index) vertex: u32) -> ShadowCutoutOut
{
	let at = batched(vertex);
	var out: ShadowCutoutOut;
	if (at.x == no_section)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		return out;
	}
	return expand_shadow_cutout(at.y, at.x);
}

@fragment
fn fs_voxel_shadow(in: VoxelOut)
{
	// Cut-out texels cast no shadow.
	if (textureSampleLevel(blockTextures, blockSampler, in.uv, in.layer, 0.0).a < 0.5) { discard; }
}

@fragment
fn fs_voxel_shadow_cutout(in: ShadowCutoutOut)
{
	if (textureSampleLevel(blockTextures, blockSampler, in.uv, in.layer, 0.0).a < 0.5) { discard; }
}

// Panes in a shadow tint map (SceneRenderer::shadow_tint_format): drawn from their section's first translucent quad.
@vertex
fn vs_voxel_tint(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> ShadowCutoutOut
{
	return expand_shadow_cutout(vertex, instance);
}

// The light a pane lets through (its colour, less its cover), and its depth; bodies of water leave the light as it is.
@fragment
fn fs_voxel_tint(in: ShadowCutoutOut) -> @location(0) vec4f
{
	let albedo = textureSample(blockTextures, smoothSampler, in.uv, in.layer);
	if (any(materials[in.layer].absorption.xyz > vec3f(0.0))) { discard; }
	return vec4f(albedo.rgb * (1.0 - albedo.a), in.position.z);
}

fn unpack_light(value: u32) -> vec4f
{
	return vec4f(f32(value & 15u), f32((value >> 4u) & 15u), f32((value >> 8u) & 15u), f32((value >> 12u) & 15u)) / 15.0;
}

// How far a vertex at `world` (the world position modulo 1024, so every frequency here completes whole cycles in 1024
// blocks and in 3600 seconds) is blown at `time`. A smooth function of position and time only, so vertices shared by
// unmerged faces move together and leave no cracks. `height` is 0 at a block's base and 1 at its top.
fn sway_offset(world: vec3f, time: f32, height: f32, sway: u32) -> vec3f
{
	let tau = 6.2831853;
	let wind = frame.wind.xy;
	let strength = min(length(wind), 2.0);
	let gust = frame.wind.z;
	// Slow rolling gusts and quicker flutters, travelling with the wind.
	let rolling = sin(tau * fract((world.x * 17.0 + world.z * 11.0) / 1024.0 - time * (150.0 / 3600.0)));
	let flutter = sin(tau * fract((world.x * 53.0 + world.z * 31.0 + world.y * 23.0) / 1024.0 - time * (1800.0 / 3600.0)));
	let wobble = sin(tau * fract((world.x * 29.0 - world.z * 41.0) / 1024.0 - time * (2700.0 / 3600.0)));
	let bend = 0.22 + 0.18 * rolling * gust + 0.08 * flutter;
	let direction = select(vec2f(0.0), wind / max(length(wind), 1e-4), strength > 1e-4);
	if (sway == 1u)
	{
		// The top of the block leans with the wind and wobbles; its base stays anchored.
		let lean = height * height * strength;
		let side = vec2f(-direction.y, direction.x) * (0.08 * wobble * lean);
		let along = direction * (bend * lean);
		return vec3f(along.x + side.x, -0.04 * lean * abs(bend), along.y + side.y);
	}
	// Canopy: everything stirs a little.
	let amount = 0.05 * (0.4 + strength);
	return vec3f(flutter * amount + direction.x * bend * 0.12 * strength, wobble * amount * 0.5,
		wobble * amount + direction.y * bend * 0.12 * strength);
}

fn expand(vertex: u32, instance: u32) -> VoxelOut
{
	let section = sections[instance];
	let index = section.quadOffset + vertex / 6u;
	let quad = quads[index];
	let lo = quad.x;
	let hi = quad.y;
	let base = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	let size = quad_size(lo);
	let face = (lo >> 28u) & 7u;
	let ambient = hi & 255u;
	let layer = (hi >> 8u) & 0xFFFFu;
	let swayClass = quad_sway(lo, hi);
	let back = ((hi >> 26u) & 1u) != 0u;

	let axis = face / 2u;
	let positive = (face & 1u) == 0u;
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;
	let isCross = face >= 6u;

	let ao = vec4f(f32(ambient & 3u), f32((ambient >> 2u) & 3u), f32((ambient >> 4u) & 3u), f32((ambient >> 6u) & 3u));
	let flip = ao.x + ao.z < ao.y + ao.w;
	var slot = vertex % 6u;
	if (!positive || (isCross && back))
	{
		// Reverse the winding for faces looking down their axis (and a cross plane's back side).
		slot = array<u32, 6>(0u, 2u, 1u, 3u, 5u, 4u)[slot];
	}
	let cornerIndex = select(splitA[slot], splitB[slot], flip && !isCross);
	let corner = corners[cornerIndex];

	var local = base;
	var normal = vec3f(0.0);
	if (isCross)
	{
		// A diagonal plane, its normal tilted upwards so it takes light from every side.
		let diagonal = select(vec3f(-0.7071, 0.0, 0.7071), vec3f(-0.7071, 0.0, -0.7071), face == 7u);
		local.x += select(corner.x, 1.0 - corner.x, face == 7u);
		local.z += corner.x;
		local.y += corner.y;
		normal = normalize(select(diagonal, -diagonal, back) * 0.45 + vec3f(0.0, 1.0, 0.0));
	}
	else
	{
		local[axis] += select(0.0, 1.0, positive);
		local[u] += corner.x * size.x;
		local[v] += corner.y * size.y;
		normal[axis] = select(-1.0, 1.0, positive);
		local.y -= corner_inset(lo, hi, cornerIndex);
		// Sloped top faces (e.g. distant terrain LoDs and flowing liquids) take their true tilted normal.
		if (quad_lowered(lo) && axis == 1u && positive)
		{
			let i0 = corner_inset(lo, hi, 0u);
			let i1 = corner_inset(lo, hi, 1u);
			let i2 = corner_inset(lo, hi, 2u);
			let i3 = corner_inset(lo, hi, 3u);
			let dhdx = ((i0 - i3) + (i1 - i2)) * 0.5;
			let dhdz = ((i0 - i1) + (i3 - i2)) * 0.5;
			normal = normalize(vec3f(-dhdx, 1.0, -dhdz));
		}
	}

	// Textures run along the world's vertical on side faces.
	var uv: vec2f;
	if (isCross)
	{
		uv = vec2f(corner.x, -local.y);
	}
	else if (axis == 1u)
	{
		uv = local.xz;
	}
	else if (axis == 0u)
	{
		uv = vec2f(local.z, -local.y);
	}
	else
	{
		uv = vec2f(local.x, -local.y);
	}
	uv /= texture_span(section);

	var light = vec4f(0.0, 0.0, 0.0, 1.0);
	if ((section.flags & 1u) != 0u)
	{
		let packed = quadLights[index];
		let word = select(packed.y, packed.x, cornerIndex < 2u);
		light = unpack_light(select(word >> 16u, word & 0xFFFFu, cornerIndex % 2u == 0u));
	}
	// Inside the indirect volume its radiance cascades carry this mesh's light from glowing blocks (flag 8: its voxels are
	// the volume's); the baked block light gives way to them.
	if ((section.flags & 8u) != 0u)
	{
		let inVolume = section.model * vec4f(local, 1.0);
		light = vec4f(light.rgb * sqrt(max(1.0 - indirect_glow_weight(inVolume.xyz), 0.0)), light.w);
	}

	var relative = section.model * vec4f(local, 1.0);
	var previous = section.previousModel * vec4f(local, 1.0);
	var sway = vec3f(0.0);
	if (swayClass != 0u && frame.wind.w > 0.5 && (section.flags & 2u) == 0u)
	{
		// Blown by the wind, fading out with distance; last frame's offset is taken at last frame's time, for motion vectors.
		let fade = 1.0 - smoothstep(64.0, 96.0, length(relative.xyz));
		if (fade > 0.0)
		{
			let world = relative.xyz + frame.wrapped.xyz;
			let height = clamp(local.y - base.y, 0.0, 1.0);
			sway = sway_offset(world, frame.time.x, height, swayClass) * fade;
			relative = vec4f(relative.xyz + sway, relative.w);
			previous = vec4f(previous.xyz + sway_offset(world, frame.time.x - frame.time.y, height, swayClass) * fade, previous.w);
		}
	}
	var out: VoxelOut;
	out.relative = relative.xyz;
	out.sway = sway;
	out.normal = normalize((section.model * vec4f(normal, 0.0)).xyz);
	out.faceId = face;
	out.section = instance;
	out.uv = uv;
	out.layer = layer;
	out.ambient = ao[cornerIndex] / 3.0;
	out.light = light;
	out.current = frame.unjitteredViewProjection * relative;
	out.previous = frame.previousViewProjection * previous;
	return out;
}

// Between a quad's corners (corner order), as its two triangles interpolate: split along 0-2, or 1-3 if `flip`.
fn corner_weights(p: vec2f, flip: bool) -> vec4f
{
	if (flip)
	{
		if (p.x + p.y >= 1.0) { return vec4f(0.0, 1.0 - p.y, p.x + p.y - 1.0, 1.0 - p.x); }
		return vec4f(1.0 - p.x - p.y, p.x, 0.0, p.y);
	}
	if (p.y <= p.x) { return vec4f(1.0 - p.x, p.x - p.y, p.y, 0.0); }
	return vec4f(1.0 - p.y, 0.0, p.x, p.y - p.x);
}

// What `expand` would have passed to a pixel of a face, from the face itself, where the pixel is and how far the wind has
// moved it there (last frame's movement is taken as this one's: they hardly differ from afar).
fn voxel_at(position: vec4f, id: u32, sway: vec3f) -> VoxelOut
{
	let entry = batches[id / 64u];
	let section = entry.x;
	let model = sections[section].model;
	let index = sections[section].quadOffset + entry.y + id % 64u;
	let quad = quads[index];
	let lo = quad.x;
	let hi = quad.y;
	let base = vec3f(f32(lo & 63u), f32((lo >> 6u) & 63u), f32((lo >> 12u) & 63u));
	let size = quad_size(lo);
	let face = (lo >> 28u) & 7u;
	let ambient = hi & 255u;
	let flags = sections[section].flags;
	let axis = face / 2u;
	let positive = (face & 1u) == 0u;
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;

	// The point on the pixel's ray at its depth, in the section's space (models are rigid, or uniformly scaled), and from
	// there exactly on the face.
	let seen = pixel_relative(position) - sway;
	let linear = mat3x3f(model[0].xyz, model[1].xyz, model[2].xyz);
	var local = (seen - model[3].xyz) * linear / dot(model[0].xyz, model[0].xyz);
	var normal = vec3f(0.0);
	let isCross = face >= 6u;
	if (!isCross) { normal[axis] = select(-1.0, 1.0, positive); }
	let lowered = quad_lowered(lo);
	if (!lowered && !isCross) { local[axis] = base[axis] + select(0.0, 1.0, positive); }
	var across = vec2f(local[u] - base[u], local[v] - base[v]) / size;
	if (isCross)
	{
		// (As expand has it.)
		let diagonal = select(vec3f(-0.7071, 0.0, 0.7071), vec3f(-0.7071, 0.0, -0.7071), face == 7u);
		normal = normalize(select(diagonal, -diagonal, ((hi >> 26u) & 1u) != 0u) * 0.45 + vec3f(0.0, 1.0, 0.0));
		across = local.zy - base.zy;
	}
	else if (lowered)
	{
		let insets = vec4f(corner_inset(lo, hi, 0u), corner_inset(lo, hi, 1u), corner_inset(lo, hi, 2u), corner_inset(lo, hi, 3u));
		if (axis != 1u)
		{
			// A side whose top edge slopes: how far up it is, of its height there.
			let up = select(across.y, across.x, axis == 0u);
			let along = select(across.x, across.y, axis == 0u);
			let top = 1.0 - select(mix(insets.w, insets.z, along), mix(insets.y, insets.z, along), axis == 0u);
			let risen = up / max(top, 1e-3);
			across = select(vec2f(across.x, risen), vec2f(risen, across.y), axis == 0u);
		}
		else if (positive)
		{
			let dhdx = ((insets.x - insets.w) + (insets.y - insets.z)) * 0.5;
			let dhdz = ((insets.x - insets.y) + (insets.w - insets.z)) * 0.5;
			normal = normalize(vec3f(-dhdx, 1.0, -dhdz));
		}
	}
	let ao = vec4f(f32(ambient & 3u), f32((ambient >> 2u) & 3u), f32((ambient >> 4u) & 3u), f32((ambient >> 6u) & 3u));
	let weights = corner_weights(clamp(across, vec2f(0.0), vec2f(1.0)), ao.x + ao.z < ao.y + ao.w && !isCross);

	let relative = model * vec4f(local, 1.0) + vec4f(sway, 0.0);
	var light = vec4f(0.0, 0.0, 0.0, 1.0);
	if ((flags & 1u) != 0u)
	{
		let packed = quadLights[index];
		light = unpack_light(packed.x & 0xFFFFu) * weights.x + unpack_light(packed.x >> 16u) * weights.y
			+ unpack_light(packed.y & 0xFFFFu) * weights.z + unpack_light(packed.y >> 16u) * weights.w;
	}
	if ((flags & 8u) != 0u) { light = vec4f(light.rgb * sqrt(max(1.0 - indirect_glow_weight(relative.xyz), 0.0)), light.w); }

	var out: VoxelOut;
	out.position = position;
	out.relative = relative.xyz;
	out.sway = sway;
	out.normal = normalize(linear * normal);
	out.faceId = face;
	out.section = section;
	// Textures run along the world's vertical on side faces.
	out.uv = select(select(vec2f(select(local.x, local.z, axis == 0u), -local.y), local.xz, axis == 1u), vec2f(across.x, -local.y), isCross)
		/ f32(1u << ((flags >> 8u) & 15u));
	out.layer = (hi >> 8u) & 0xFFFFu;
	out.ambient = dot(ao, weights) / 3.0;
	out.light = light;
	out.current = frame.unjitteredViewProjection * relative;
	out.previous = frame.previousViewProjection * (sections[section].previousModel * vec4f(local, 1.0) + vec4f(sway, 0.0));
	return out;
}

// The world directions of the texture's u and v on a quad: its face's, turned by its section's model. Rebuilt per pixel from
// the face and section, which are the same all over the quad, rather than carried from the vertices.
struct Basis
{
	tangent: vec3f,
	bitangent: vec3f,
};

fn tangent_basis(face: u32, section: u32) -> Basis
{
	var tangent: vec3f;
	var bitangent: vec3f;
	if (face >= 6u)
	{
		tangent = select(vec3f(0.7071, 0.0, 0.7071), vec3f(-0.7071, 0.0, 0.7071), face == 7u);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}
	else if (face / 2u == 1u)
	{
		tangent = vec3f(1.0, 0.0, 0.0);
		bitangent = vec3f(0.0, 0.0, 1.0);
	}
	else if (face / 2u == 0u)
	{
		tangent = vec3f(0.0, 0.0, 1.0);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}
	else
	{
		tangent = vec3f(1.0, 0.0, 0.0);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}
	let model = sections[section].model;
	return Basis(normalize((model * vec4f(tangent, 0.0)).xyz), normalize((model * vec4f(bitangent, 0.0)).xyz));
}

struct Surface
{
	albedo: vec4f,
	normal: vec3f,
	roughness: f32,
	emission: f32,	// the material texture's mask
	tilt: vec2f,	// the tangent-space normal's x and y (refraction offsets)
	height: f32,	// animated wave height (0..1, 0.5 at rest)
	splash: f32,	// rain impact splash and ring crest highlight on open water
	shade: f32,	// how much of the sun's direct light the relief's own walls keep off (0 none; below 0, sunlit walls add)
};

// Relief (VoxelMaterial::relief). Each solid block is a grid of texel-sized cells, worn from its open faces: a cell is
// empty where it lies shallower below an open face than that face's height field there. So the block has one shape
// whichever face draws it (its edges agree), and the height fields come from noise across the world (every block worn
// differently), with the texture's darker texels sunk in patches away from the edges, and the open edges worn round.
// Faces march the ray from the camera through those cells. Worked out in the indirect light volume's space (whole
// blocks, so cells line up with the world's texels), or, for a section with its own occupancy, in the section's.
struct Relief
{
	hit: bool,	// false: the ray left through an open edge (nothing of this block is there)
	normal: vec3f,	// in the relief's space (relief_to_world)
	uv: vec2f,	// the texel it hit, as texture coordinates
	depth: f32,	// how far below the face, in texels
	shade: f32,	// the sun's light kept off it by the relief round it (0 none, 1 all)
};

// A block, as the relief sees it: solid, and which of its faces are open (bits in face order: +X, -X, +Y, -Y, +Z, -Z).
struct ReliefBlock
{
	solid: bool,
	open: u32,
};

// Relief wear for one face group (top +Y or sides).
struct FaceWear
{
	relief: f32,
	bevel: f32,
	noise: f32,
	grain: f32,
	texStrength: f32,
	layer: u32,
	average: f32,	// the texture's average luminance
};

// What a march wears blocks with: separate profiles for top (+Y) and side faces so multi-material blocks agree at edges.
struct ReliefWear
{
	res: i32,
	top: FaceWear,
	side: FaceWear,
};

fn material_has_relief(m: Material) -> bool
{
	if (m.relief.x > 0.0 || m.relief.y > 0.0) { return true; }
	if (m.reliefExtra.y >= 0.0)
	{
		let tm = materials[u32(m.reliefExtra.y)];
		if (tm.relief.x > 0.0 || tm.relief.y > 0.0) { return true; }
	}
	if (m.reliefExtra.z >= 0.0)
	{
		let sm = materials[u32(m.reliefExtra.z)];
		if (sm.relief.x > 0.0 || sm.relief.y > 0.0) { return true; }
	}
	return false;
}

fn make_face_wear(layer: u32, loadAverage: bool) -> FaceWear
{
	let m = materials[layer];
	var w: FaceWear;
	w.relief = round(m.relief.x);
	w.bevel = round(m.relief.y);
	w.noise = clamp(m.relief.z, 0.0, 1.0);
	w.grain = clamp(m.relief.w, 0.0, 1.0);
	w.texStrength = clamp(m.reliefExtra.x, 0.0, 1.0);
	w.layer = layer;
	w.average = 0.0;
	if (loadAverage && w.relief > 0.0 && w.texStrength > 0.0)
	{
		w.average = luminance(textureLoad(blockTextures, vec2i(0), layer, i32(textureNumLevels(blockTextures)) - 1).rgb);
	}
	return w;
}

fn make_relief_wear(in: VoxelOut, material: Material, loadAverage: bool) -> ReliefWear
{
	var wear: ReliefWear;
	wear.res = i32(textureDimensions(blockTextures).x);
	let topLayer = select(in.layer, u32(material.reliefExtra.y), material.reliefExtra.y >= 0.0);
	let sideLayer = select(in.layer, u32(material.reliefExtra.z), material.reliefExtra.z >= 0.0);
	wear.top = make_face_wear(topLayer, loadAverage);
	if (sideLayer == topLayer)
	{
		wear.side = wear.top;
	}
	else
	{
		wear.side = make_face_wear(sideLayer, loadAverage);
	}
	return wear;
}

// The space a face's relief is worked out in: the point, the ray to it, the sun and the face's normal there.
struct ReliefSpace
{
	local: vec3f,
	viewDir: vec3f,
	sun: vec3f,
	normal: vec3f,
};

const no_occupancy = 0xFFFFFFFFu;
// Which blocks are solid: a section's own occupancy (where it starts among the quads), or the indirect light volume's voxels;
// and which block the space starts at, for the noise. Set by enter_relief.
var<private> reliefOccupancy: u32 = no_occupancy;
var<private> reliefOrigin: vec3i;

// Whether a section's faces have relief: it has its own occupancy, or it lines up with the indirect light volume's voxels.
fn relief_section(section: u32) -> bool
{
	if ((sections[section].flags & 16u) != 0u) { return true; }
	let m = sections[section].model;
	return frame.indirectOffset.w > 0.5 && abs(m[0].x - 1.0) < 1e-4 && abs(m[1].y - 1.0) < 1e-4 && abs(m[2].z - 1.0) < 1e-4;
}

fn enter_relief(in: VoxelOut) -> ReliefSpace
{
	var out: ReliefSpace;
	out.viewDir = normalize(in.relative);
	out.sun = frame.sunDirection.xyz;
	out.normal = in.normal;
	if ((sections[in.section].flags & 16u) == 0u)
	{
		reliefOccupancy = no_occupancy;
		reliefOrigin = frame.indirectOrigin.xyz;
		out.local = in.relative + frame.indirectOffset.xyz;
		return out;
	}
	let model = sections[in.section].model;
	// (Rigid, so multiplying from the left turns back.)
	let turn = mat3x3f(model[0].xyz, model[1].xyz, model[2].xyz);
	reliefOccupancy = sections[in.section].quadOffset + sections[in.section].opaque + sections[in.section].translucent;
	// The last word: the chunk's coordinates, 10 signed bits each.
	let chunk = quads[reliefOccupancy + occupancy_words / 2u].y;
	reliefOrigin = (vec3i(bitcast<i32>(chunk << 22u), bitcast<i32>(chunk << 12u), bitcast<i32>(chunk << 2u)) >> vec3u(22u)) * 32;
	out.local = (in.relative - model[3].xyz) * turn;
	out.viewDir = normalize(out.viewDir * turn);
	out.sun = normalize(out.sun * turn);
	out.normal = normalize(in.normal * turn);
	return out;
}

// A direction in the relief's space, back in the world.
fn relief_to_world(section: u32, n: vec3f) -> vec3f
{
	if ((sections[section].flags & 16u) == 0u) { return n; }
	let model = sections[section].model;
	return normalize(mat3x3f(model[0].xyz, model[1].xyz, model[2].xyz) * n);
}

// voxel::VoxelOccupancy: a bit for each voxel of a chunk with one more all round, x fastest, then z, then y.
const occupancy_size = 34;
const occupancy_words = 1229u;

// Opaque solid in the section's own occupancy or the indirect light volume (`cell` in its voxels): outside it, or not yet
// known, counts as solid so nothing is cut away by mistake. See-through voxels (water, glass, leaves; alpha <= 0.75) count as
// open, matching the voxel mesher so underwater and behind-glass faces receive full relief.
fn relief_solid(cell: vec3i) -> bool
{
	if (reliefOccupancy != no_occupancy)
	{
		if (any(cell < vec3i(-1)) || any(cell >= vec3i(occupancy_size - 1))) { return true; }
		let bit = u32(((cell.y + 1) * occupancy_size + cell.z + 1) * occupancy_size + cell.x + 1);
		let word = quads[reliefOccupancy + bit / 64u][(bit / 32u) & 1u];
		return ((word >> (bit & 31u)) & 1u) != 0u;
	}
	if (any(cell < vec3i(0)) || any(cell >= indirect_size)) { return true; }
	return textureLoad(indirectVoxels, indirect_wrap(frame.indirectOrigin.xyz + cell), 0).a > 0.75;
}

fn relief_block(b: vec3i) -> ReliefBlock
{
	var out: ReliefBlock;
	out.solid = relief_solid(b);
	if (!out.solid) { return out; }
	out.open = select(0u, 1u, !relief_solid(b + vec3i(1, 0, 0))) | select(0u, 2u, !relief_solid(b - vec3i(1, 0, 0)))
		| select(0u, 4u, !relief_solid(b + vec3i(0, 1, 0))) | select(0u, 8u, !relief_solid(b - vec3i(0, 1, 0)))
		| select(0u, 16u, !relief_solid(b + vec3i(0, 0, 1))) | select(0u, 32u, !relief_solid(b - vec3i(0, 0, 1)));
	return out;
}

// A face's texture coordinates at a point: as the vertices make them (expand); the textures repeat every block, so any
// whole-block offset gives the same texels.
fn relief_uv(axis: u32, q: vec3f) -> vec2f
{
	if (axis == 1u) { return q.xz; }
	if (axis == 0u) { return vec2f(q.z, -q.y); }
	return vec2f(q.x, -q.y);
}

// Smooth value noise (0..1) over a plane of texels, in lumps `size` texels across.
fn relief_lumps(u: i32, v: i32, plane: i32, size: f32) -> f32
{
	let p = (vec2f(f32(u), f32(v)) + 0.5) / size;
	let i = vec2i(floor(p));
	let f = fract(p);
	let s = f * f * (3.0 - 2.0 * f);
	let a = mix(lattice_hash(vec3i(i.x, i.y, plane)), lattice_hash(vec3i(i.x + 1, i.y, plane)), s.x);
	let b = mix(lattice_hash(vec3i(i.x, i.y + 1, plane)), lattice_hash(vec3i(i.x + 1, i.y + 1, plane)), s.x);
	return mix(a, b, s.y);
}

// How deep (texels) open face `f` of the block at world block `wb` is worn over the cell `t` (0..res-1 in each axis).
fn relief_face_height(wb: vec3i, t: vec3i, f: u32, open: u32, fw: FaceWear, res: i32) -> f32
{
	let axis = f / 2u;
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;
	// The plane the face lies in, shared by every block's face in it, so the wear runs on across them.
	let plane = (wb[axis] + select(0, 1, (f & 1u) == 0u)) * 8 + i32(f);
	let wu = wb[u] * res + t[u];
	let wv = wb[v] * res + t[v];
	// How far the cell is from the face's open edges (in its plane).
	var edge = res;
	if ((open & (1u << (2u * u))) != 0u) { edge = min(edge, res - 1 - t[u]); }
	if ((open & (1u << (2u * u + 1u))) != 0u) { edge = min(edge, t[u]); }
	if ((open & (1u << (2u * v))) != 0u) { edge = min(edge, res - 1 - t[v]); }
	if ((open & (1u << (2u * v + 1u))) != 0u) { edge = min(edge, t[v]); }
	var h = 0.0;
	if (fw.relief > 0.0)
	{
		if (fw.noise > 0.0)
		{
			let g = fw.grain;
			let wBroad = mix(0.80, 0.10, g);
			let wFine = g * g * 0.65;
			let wMid = 1.0 - wBroad - wFine;
			let broad = relief_lumps(wu, wv, plane, 6.0);
			let mid = relief_lumps(wu + 1013, wv - 2087, plane, 2.5);
			let fine = lattice_hash(vec3i(wu, wv, plane + 7919));
			let n = broad * wBroad + mid * wMid + fine * wFine;
			let cut = mix(0.48, 0.12, g * g);
			let worn = clamp((n - cut) / max(1.0 - cut, 0.01), 0.0, 1.0) * fw.noise;
			h = min(floor(worn * (fw.relief + 1.0)), fw.relief);
		}
		if (fw.texStrength > 0.0)
		{
			// Uniform/processed materials (noise == 0, bevel == 0) carve texture grooves cleanly to open edges;
			// noisy/beveled materials keep texture carving away from open edges and blend in a broad patch mask.
			let inBounds = (fw.noise <= 0.0 && fw.bevel <= 0.0) || f32(edge) >= max(fw.relief, fw.bevel);
			if (inBounds)
			{
				var texFactor = fw.texStrength;
				if (fw.noise > 0.0)
				{
					let patchMask = smoothstep(0.35, 0.55, relief_lumps(wu - 577, wv + 331, plane, 9.0));
					texFactor *= mix(1.0, patchMask, fw.noise);
				}
				if (texFactor > 0.01)
				{
					var q = vec3f(0.0);
					q[u] = (f32(wu) + 0.5) / f32(res);
					q[v] = (f32(wv) + 0.5) / f32(res);
					let texel = vec2i(floor(fract(relief_uv(axis, q)) * f32(res)));
					let lum = luminance(textureLoad(blockTextures, texel, fw.layer, 0).rgb);
					let dark = clamp((fw.average - lum) / max(fw.average, 0.04) * 2.0, 0.0, 1.0);
					h = max(h, round(dark * texFactor * fw.relief));
				}
			}
		}
	}
	// Worn round towards open edges.
	return max(h, fw.bevel - f32(edge));
}

// Whether cell `t` of the block at volume block `b` is solid.
fn relief_occupied(info: ReliefBlock, b: vec3i, t: vec3i, wear: ReliefWear) -> bool
{
	if (!info.solid) { return false; }
	if (info.open == 0u) { return true; }
	let wb = reliefOrigin + b;
	for (var f = 0u; f < 6u; f++)
	{
		if ((info.open & (1u << f)) == 0u) { continue; }
		var fw = wear.side;
		if (f == 2u) { fw = wear.top; }
		let reach = max(fw.relief, fw.bevel);
		if (reach <= 0.0) { continue; }
		let axis = f / 2u;
		let d = select(t[axis], wear.res - 1 - t[axis], (f & 1u) == 0u);
		if (f32(d) >= reach) { continue; }
		if (f32(d) < relief_face_height(wb, t, f, info.open, fw, wear.res)) { return false; }
	}
	return true;
}

// Marches the ray from the camera through the cells from a face's pixel.
fn relief_march(in: VoxelOut, material: Material) -> Relief
{
	var r: Relief;
	r.hit = true;
	let space = enter_relief(in);
	r.normal = space.normal;
	r.uv = in.uv;
	let wear = make_relief_wear(in, material, true);
	let resF = f32(wear.res);
	let maxReach = max(max(wear.top.relief, wear.top.bevel), max(wear.side.relief, wear.side.bevel));
	if (maxReach <= 0.0) { return r; }

	let axis = in.faceId / 2u;
	let sgn = select(-1.0, 1.0, (in.faceId & 1u) == 0u);
	let local = space.local;
	let dir = space.viewDir * resF;	// texels per block travelled
	let dd = -sgn * dir[axis];	// depth gained per block travelled
	if (dd <= 0.0) { r.hit = false; return r; }
	let planeT = round(local[axis]) * resF;

	// Start just inside the face, in its own block. A pixel right on a block edge can round slightly across the boundary
	// into an empty neighbour (open silhouette edge) or a buried neighbour whose face is not open: nudge it back into
	// the block that owns this face so it marches (and bevels/discards) instead of drawing a flat outline or wrong block.
	let faceBit = 1u << in.faceId;
	var pos = local * resF;
	pos[axis] = planeT - sgn * 1e-3;
	var cell = vec3i(floor(pos));
	var b = vec3i(floor(vec3f(cell) / resF));
	var info = relief_block(b);
	if (!info.solid || (info.open & faceBit) == 0u)
	{
		let u = (axis + 1u) % 3u;
		let v = (axis + 2u) % 3u;
		let bu = round(pos[u] / resF) * resF;
		let bv = round(pos[v] / resF) * resF;
		let nearU = abs(pos[u] - bu) < 0.05;
		let nearV = abs(pos[v] - bv) < 0.05;
		let nu = bu + select(-1e-3, 1e-3, pos[u] < bu);
		let nv = bv + select(-1e-3, 1e-3, pos[v] < bv);
		var found = false;
		for (var k = 1u; k <= 3u; k++)
		{
			if ((k & 1u) != 0u && !nearU) { continue; }
			if ((k & 2u) != 0u && !nearV) { continue; }
			var p = pos;
			if ((k & 1u) != 0u) { p[u] = nu; }
			if ((k & 2u) != 0u) { p[v] = nv; }
			let nc = vec3i(floor(p));
			let nb = vec3i(floor(vec3f(nc) / resF));
			let ni = relief_block(nb);
			if (ni.solid && (ni.open & faceBit) != 0u)
			{
				pos = p;
				cell = nc;
				b = nb;
				info = ni;
				found = true;
				break;
			}
		}
		if (!found) { return r; }
	}
	let b0 = b;

	let step = vec3i(select(vec3i(-1), vec3i(1), dir > vec3f(0.0)));
	let inv = select(vec3f(1e9), 1.0 / abs(dir), abs(dir) > vec3f(1e-6));
	var tMax = select(pos - vec3f(cell), vec3f(cell + vec3i(1)) - pos, dir > vec3f(0.0)) * inv;
	var tEnter = 0.0;
	var crossed = 3u;	// the axis last crossed (3: none yet)
	var tHit = -1.0;
	for (var i = 0; i < 64; i++)
	{
		let nb = vec3i(floor(vec3f(cell) / resF));
		if (any(nb != b))
		{
			b = nb;
			info = relief_block(b);
			if (!info.solid)
			{
				// Left solid terrain through an open edge: nothing of this block is here.
				r.hit = false;
				return r;
			}
		}
		if (relief_occupied(info, b, cell - b * wear.res, wear))
		{
			tHit = tEnter;
			if (crossed < 3u) { r.normal = vec3f(0.0); r.normal[crossed] = -f32(step[crossed]); }
			break;
		}
		if (tEnter * dd > resF)
		{
			r.hit = false;
			return r;
		}
		var a = 0u;
		if (tMax.y < tMax[a]) { a = 1u; }
		if (tMax.z < tMax[a]) { a = 2u; }
		tEnter = tMax[a];
		tMax[a] += inv[a];
		cell[a] += step[a];
		crossed = a;
	}
	if (tHit < 0.0) { return r; }
	r.depth = tHit * dd;
	let hitPos = pos + dir * tHit;
	if (tHit > 0.0)
	{
		// The texel hit (a wall's just inside its cell), clamped inside the starting block so stepping into a solid
		// neighbour never wraps the face's texture to its opposite edge.
		let bMin = vec3f(b0 * wear.res) + 0.5;
		let bMax = vec3f((b0 + 1) * wear.res) - 0.5;
		r.uv = relief_uv(axis, clamp(hitPos - r.normal * 0.25, bMin, bMax) / resF);
	}

	// The sun kept off by the relief: from the hit towards the sun, cell by cell, until above the face or out in air.
	let sun = space.sun;
	if (r.depth > 0.0 && dot(sun, r.normal) > 0.0)
	{
		let sdir = sun * resF;
		let spos = hitPos + r.normal * 0.01;
		var scell = vec3i(floor(spos));
		let sstep = vec3i(select(vec3i(-1), vec3i(1), sdir > vec3f(0.0)));
		let sinv = select(vec3f(1e9), 1.0 / abs(sdir), abs(sdir) > vec3f(1e-6));
		var sMax = select(spos - vec3f(scell), vec3f(scell + vec3i(1)) - spos, sdir > vec3f(0.0)) * sinv;
		for (var i = 0; i < 24; i++)
		{
			var a = 0u;
			if (sMax.y < sMax[a]) { a = 1u; }
			if (sMax.z < sMax[a]) { a = 2u; }
			let tNext = sMax[a];
			sMax[a] += sinv[a];
			scell[a] += sstep[a];
			let at = spos + sdir * tNext;
			if (sgn * (planeT - at[axis]) <= 0.0) { break; }
			let nb = vec3i(floor(vec3f(scell) / resF));
			if (any(nb != b))
			{
				b = nb;
				info = relief_block(b);
				if (!info.solid) { break; }
			}
			if (relief_occupied(info, b, scell - b * wear.res, wear))
			{
				r.shade = 1.0;
				break;
			}
		}
	}
	return r;
}

// Fast hit-only march for the depth pre-pass: no uv, no normal, no sun shadow march.
fn relief_hit(in: VoxelOut, material: Material) -> bool
{
	var wear = make_relief_wear(in, material, false);
	let resF = f32(wear.res);
	let reach = max(max(wear.top.relief, wear.top.bevel), max(wear.side.relief, wear.side.bevel));
	if (reach <= 0.0) { return true; }

	let axis = in.faceId / 2u;
	let sgn = select(-1.0, 1.0, (in.faceId & 1u) == 0u);
	let space = enter_relief(in);
	let local = space.local;
	let dir = space.viewDir * resF;
	let dd = -sgn * dir[axis];
	if (dd <= 0.0) { return false; }
	let planeT = round(local[axis]) * resF;

	let faceBit = 1u << in.faceId;
	var pos = local * resF;
	pos[axis] = planeT - sgn * 1e-3;
	var cell = vec3i(floor(pos));
	var b = vec3i(floor(vec3f(cell) / resF));
	var info = relief_block(b);
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;
	if (!info.solid || (info.open & faceBit) == 0u)
	{
		let bu = round(pos[u] / resF) * resF;
		let bv = round(pos[v] / resF) * resF;
		let nearU = abs(pos[u] - bu) < 0.05;
		let nearV = abs(pos[v] - bv) < 0.05;
		let nu = bu + select(-1e-3, 1e-3, pos[u] < bu);
		let nv = bv + select(-1e-3, 1e-3, pos[v] < bv);
		var found = false;
		for (var k = 1u; k <= 3u; k++)
		{
			if ((k & 1u) != 0u && !nearU) { continue; }
			if ((k & 2u) != 0u && !nearV) { continue; }
			var p = pos;
			if ((k & 1u) != 0u) { p[u] = nu; }
			if ((k & 2u) != 0u) { p[v] = nv; }
			let nc = vec3i(floor(p));
			let nb = vec3i(floor(vec3f(nc) / resF));
			let ni = relief_block(nb);
			if (ni.solid && (ni.open & faceBit) != 0u)
			{
				pos = p;
				cell = nc;
				b = nb;
				info = ni;
				found = true;
				break;
			}
		}
		if (!found) { return true; }
	}

	// Exact interior fast-path: if the ray reaches depth `reach` (where the block's core is guaranteed solid) while
	// still inside `b` and at least `reach` texels from any open side face of `b`, it can never discard.
	let tCore = reach / dd;
	let lu = pos[u] + dir[u] * tCore - f32(b[u]) * resF;
	let lv = pos[v] + dir[v] * tCore - f32(b[v]) * resF;
	let minU = select(0.0, reach, (info.open & (1u << (2u * u + 1u))) != 0u);
	let maxU = resF - select(0.0, reach, (info.open & (1u << (2u * u))) != 0u);
	let minV = select(0.0, reach, (info.open & (1u << (2u * v + 1u))) != 0u);
	let maxV = resF - select(0.0, reach, (info.open & (1u << (2u * v))) != 0u);
	if (lu >= minU && lu < maxU && lv >= minV && lv < maxV) { return true; }

	let maxMip = i32(textureNumLevels(blockTextures)) - 1;
	if (wear.top.relief > 0.0 && wear.top.texStrength > 0.0)
	{
		wear.top.average = luminance(textureLoad(blockTextures, vec2i(0), wear.top.layer, maxMip).rgb);
	}
	if (wear.side.layer == wear.top.layer)
	{
		wear.side.average = wear.top.average;
	}
	else if (wear.side.relief > 0.0 && wear.side.texStrength > 0.0)
	{
		wear.side.average = luminance(textureLoad(blockTextures, vec2i(0), wear.side.layer, maxMip).rgb);
	}

	let step = vec3i(select(vec3i(-1), vec3i(1), dir > vec3f(0.0)));
	let inv = select(vec3f(1e9), 1.0 / abs(dir), abs(dir) > vec3f(1e-6));
	var tMax = select(pos - vec3f(cell), vec3f(cell + vec3i(1)) - pos, dir > vec3f(0.0)) * inv;
	var tEnter = 0.0;
	for (var i = 0; i < 64; i++)
	{
		let nb = vec3i(floor(vec3f(cell) / resF));
		if (any(nb != b))
		{
			b = nb;
			info = relief_block(b);
			if (!info.solid) { return false; }
		}
		if (relief_occupied(info, b, cell - b * wear.res, wear)) { return true; }
		if (tEnter * dd > resF) { return false; }
		var a = 0u;
		if (tMax.y < tMax[a]) { a = 1u; }
		if (tMax.z < tMax[a]) { a = 2u; }
		tEnter = tMax[a];
		tMax[a] += inv[a];
		cell[a] += step[a];
	}
	return true;
}

fn rotate_2d(v: vec2f, c: f32, s: f32) -> vec2f
{
	return vec2f(v.x * c - v.y * s, v.x * s + v.y * c);
}

// One scale of scrolling waves rotated by `angle` so stacked octaves do not align into a repeating grid.
fn wave(p: vec2f, dx: vec2f, dy: vec2f, scale: f32, drift: vec2f, angle: f32, layer: u32) -> vec2f
{
	let c = cos(angle);
	let s = sin(angle);
	let rp = rotate_2d(p, c, s);
	let rdx = rotate_2d(dx, c, s);
	let rdy = rotate_2d(dy, c, s);
	let n = textureSampleGrad(materialTextures, smoothSampler, rp / scale + drift, layer, rdx / scale, rdy / scale).rg * 2.0 - 1.0;
	return rotate_2d(n, c, -s);
}

// How much of a wave of this wave vector the pixel grid resolves: all of it under 1 radian of phase a pixel, none over
// 2.5.
fn wave_resolved(k: vec2f, dx: vec2f, dy: vec2f) -> f32
{
	return 1.0 - smoothstep(1.0, 2.5, abs(dot(dx, k)) + abs(dot(dy, k)));
}

// Multi-directional procedural swell: returns (slopeX, slopeY, height 0..1) for parallax displacement and wave normals.
fn wave_swell(p: vec2f, dx: vec2f, dy: vec2f, t: f32, scale: f32) -> vec3f
{
	let tau = 6.2831853;
	let d0 = vec2f(0.860, 0.510);
	let d1 = vec2f(-0.420, 0.908);
	let d2 = vec2f(0.280, -0.960);
	let d3 = vec2f(-0.920, -0.392);

	let k0 = tau / max(scale * 0.85, 1.0);
	let k1 = tau / max(scale * 0.53, 1.0);
	let k2 = tau / max(scale * 0.31, 1.0);
	let k3 = tau / max(scale * 0.19, 1.0);

	let p0 = dot(p, d0) * k0 + t * 1.35;
	let p1 = dot(p, d1) * k1 + t * 1.75;
	let p2 = dot(p, d2) * k2 + t * 2.15;
	let p3 = dot(p, d3) * k3 + t * 2.65;

	// Each wave fades out as it shrinks towards a pixel across, where it would alias.
	let a0 = 0.28 * wave_resolved(d0 * k0, dx, dy);
	let a1 = 0.22 * wave_resolved(d1 * k1, dx, dy);
	let a2 = 0.16 * wave_resolved(d2 * k2, dx, dy);
	let a3 = 0.11 * wave_resolved(d3 * k3, dx, dy);

	let h = a0 * sin(p0) + a1 * sin(p1) + a2 * sin(p2) + a3 * sin(p3);
	let g = d0 * (a0 * k0 * cos(p0))
		+ d1 * (a1 * k1 * cos(p1))
		+ d2 * (a2 * k2 * cos(p2))
		+ d3 * (a3 * k3 * cos(p3));
	return vec3f(g * (scale * 0.045), clamp(0.5 + 0.5 * h, 0.0, 1.0));
}

// World coordinates across a surface facing `n`: x and z on floors and ceilings, round the sides on walls.
fn surface_plane(in: VoxelOut, n: vec3f) -> vec2f
{
	let world = anchored_world(in);
	return select(vec2f(world.x + world.z, -world.y), world.xz, abs(n.y) >= 0.5);
}

// Lean surface evaluation for unit-scale opaque/cutout geometry: blockSampler uses Nearest magnification (crisp
// close-up pixel art) and Linear trilinear minification (smooth distance mips) in a single texture fetch.
// `grad`: the texture coordinates' screen derivatives (x then y), taken from the face before any relief moved them;
// `planeGrad`: likewise surface_plane's (so it can be called where control flow is not uniform).
fn surface_opaque(in: VoxelOut, n: vec3f, dist: f32, grad: vec4f, planeGrad: vec4f) -> Surface
{
	let material = materials[in.layer];
	var out: Surface;
	let waves = material.clear.z;
	out.albedo = textureSampleGrad(blockTextures, blockSampler, in.uv, in.layer, grad.xy, grad.zw);
	let detail = textureSampleGrad(materialTextures, blockSampler, in.uv, in.layer, grad.xy, grad.zw);
	let detailRg = detail.rg;
	out.roughness = detail.b;
	out.emission = detail.a;
	out.height = 0.5;
	out.splash = 0.0;
	let normalFade = 1.0 - smoothstep(40.0, 140.0, dist);
	var tilt = (detailRg * 2.0 - 1.0) * material.surface.z * normalFade;
	let p = surface_plane(in, n);
	let dx = planeGrad.xy;
	let dy = planeGrad.zw;
	if (waves > 0.0)
	{
		let t = frame.time.x;
		let scale = material.clear.w;
		let viewDir = normalize(in.relative);
		let swell = wave_swell(p, dx, dy, t, scale);
		let a = wave(p, dx, dy, scale, vec2f(t * 0.021, t * 0.013), 0.27, in.layer);
		let b = wave(p, dx, dy, scale * 0.43, vec2f(-t * 0.017, t * 0.029), 1.01, in.layer);
		tilt = (a * 0.40 + b * 0.32 + swell.xy * 0.45) * waves;
		tilt *= mix(0.25, 1.0, smoothstep(0.02, 0.35, abs(dot(viewDir, n))));
		out.height = swell.z;
	}
	else if (precipitation_anywhere())
	{
		weather_on_ground(&out, in, n, p, dist, true);
	}
	out.tilt = tilt;
	out.normal = n;
	if (tilt.x != 0.0 || tilt.y != 0.0)
	{
		let basis = tangent_basis(in.faceId, in.section);
		out.normal = normalize(n + basis.tangent * tilt.x + basis.bitangent * tilt.y);
	}
	return out;
}

// How much rain and snow reach a surface (0 under cover .. 1 open): by the precipitation cover over the column just
// outside it where that is known, else by its sky light.
fn weather_reach(in: VoxelOut, n: vec3f) -> f32
{
	let open = precipitation_open(in.relative + n * 0.5);
	return select(smoothstep(0.55, 0.85, in.light.w), open.x, open.y > 0.5);
}

// Rain and snow on open ground, by the weather where the surface is (precipitation_at): in rain a surface darkens and
// turns glossy as it gets wet (tops most), and up close drops splash on its top; in snow its top turns crisp white a
// sixteenth of a block (one texel of a block's texture) at a time, patchily in light snow, and up close the snow hangs a
// texel or few over the top edges of its sides.
fn weather_on_ground(s: ptr<function, Surface>, in: VoxelOut, n: vec3f, p: vec2f, dist: f32, detail: bool)
{
	let weather = precipitation_at(in.relative.xz);
	if (weather.x <= 0.001) { return; }
	let world = anchored_world(in);
	// The lip of snow over a side's top edge, where the block's top is open to the sky.
	var lip = 0.0;
	if (detail && abs(n.y) < 0.5 && weather.y > 0.001 && dist < 48.0)
	{
		let fromTop = 1.0 - fract(world.y);
		let column = i32(floor(p.x * 16.0));
		let row = i32(floor(world.y));
		let depth = (1.0 + floor(lattice_hash(vec3i(column, row, 11)) * 3.0)) / 16.0;
		if (fromTop < depth)
		{
			let above = precipitation_open(in.relative - n * 0.5 + vec3f(0.0, fromTop + 0.5, 0.0));
			let topSnow = weather.x * weather.y * above.x * above.y;
			lip = select(0.0, 1.0, lattice_hash(vec3i(column, row, 13)) < topSnow * 1.35) * (1.0 - smoothstep(32.0, 48.0, dist));
		}
	}
	let reach = weather_reach(in, n) * weather.x;
	if (reach <= 0.001 && lip <= 0.0) { return; }
	let up = smoothstep(0.5, 0.9, n.y);
	let rain = reach * (1.0 - weather.y);
	let snow = reach * weather.y;
	var albedo = (*s).albedo.rgb;
	var roughness = (*s).roughness;
	if (rain > 0.001)
	{
		let wet = rain * mix(0.55, 1.0, up);
		albedo *= 1.0 - 0.4 * wet;
		roughness = mix(roughness, 0.1, wet * 0.85);
		// Flat 2D surface splash fallback when no precipitation cover heightmap is set (otherwise 3D splashes draw in SceneWeather).
		if (detail && up > 0.0 && frame.precipitationCover.w < 0.5)
		{
			let near = 1.0 - smoothstep(14.0, 32.0, dist);
			if (near > 0.0)
			{
				let t = frame.time.x;
				let r1 = rain_layer(p, t, 1.1, 2.2, 91u);
				let r2 = rain_layer(rotate_2d(p, 0.6, 0.8), t, 1.5, 2.6, 37u);
				let splash = clamp(r1.z + r2.z * 0.8, 0.0, 1.0) * rain * up * near;
				albedo = mix(albedo, vec3f(0.85, 0.9, 0.95), splash * 0.8);
				roughness = mix(roughness, 0.05, splash);
			}
		}
	}
	let cover = max(lip, snow_cover(snow, n, p, dist, detail));
	if (cover > 0.0)
	{
		// Bright, near-white snow, a little bluer in some texels; a few glint (smooth ice crystals) in the light.
		let shade = lattice_hash(vec3i(vec2i(floor(p * 16.0)), 19));
		let white = mix(vec3f(0.84, 0.89, 0.97), vec3f(0.97, 0.98, 1.0), smoothstep(0.15, 0.6, shade));
		albedo = mix(albedo, white, cover);
		roughness = mix(roughness, select(0.7, 0.28, shade > 0.94), cover);
	}
	(*s).albedo = vec4f(albedo, (*s).albedo.a);
	(*s).roughness = roughness;
}

// How much of a surface facing `n` this much falling snow (how heavy, times how much reaches it) covers: tops only. Each
// texel is snow or not (filling in as the snow thickens), with hard edges like the block's own pixels; far off, where a
// texel is under a pixel, it is the share of them instead, so it does not shimmer.
fn snow_cover(snow: f32, n: vec3f, p: vec2f, dist: f32, detail: bool) -> f32
{
	let up = smoothstep(0.5, 0.9, n.y);
	if (snow <= 0.001 || up <= 0.0) { return 0.0; }
	let h = lattice_hash(vec3i(vec2i(floor(p * 16.0)), 7));
	let hard = select(0.0, 1.0, h < snow * 1.35);
	let soft = clamp(snow * 1.35, 0.0, 1.0);
	return mix(hard, soft, select(1.0, smoothstep(40.0, 90.0, dist), detail)) * up;
}

// A stable random value in 0..1 for a lattice cell (PCG-style integer hash).
fn lattice_hash(c: vec3i) -> f32
{
	var h = bitcast<u32>(c.x) * 747796405u + bitcast<u32>(c.y) * 2891336453u + bitcast<u32>(c.z) * 277803737u + 1u;
	h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
	h = (h >> 22u) ^ h;
	return f32(h) * (1.0 / 4294967296.0);
}

// Colour speckle for scaled (distant LoD) surfaces, standing in for the texture detail their coarse cells cannot show.
// Each speckle is a quarter of the cell, between half a block and two; the speckle is strongest on mid-tones and fades out once a speckle
// is under about a pixel, where it would only shimmer.
fn lod_speckle(albedo: vec3f, world: vec3f, n: vec3f, cellScale: f32, footprint: f32) -> vec3f
{
	let size = clamp(cellScale * 0.25, 0.5, 2.0);
	let fade = smoothstep(0.7, 2.0, size / max(footprint, 1e-4));
	let luminance = dot(albedo, vec3f(0.3333));
	let strength = 0.12 * fade * (1.0 - pow(luminance * 2.0 - 1.0, 2.0));
	let cell = vec3i(floor((world + n * 0.001) / size));
	let r = lattice_hash(cell) * 2.0 - 1.0;
	return clamp(albedo + (1.0 - albedo) * (r * strength), vec3f(0.0), vec3f(1.0));
}

// Fast coarse-mip surface evaluation for scaled (distant LoD) sections: skips full-res nearest and anisotropic
// albedo fetches and per-texel normal maps, reading only the coarse mip level (plus broad waves for distant water).
fn surface_scaled(in: VoxelOut, n: vec3f, cellScale: f32) -> Surface
{
	let material = materials[in.layer];
	var out: Surface;
	let lodMip = clamp(log2(max(cellScale, 1.0)) + 1.0, 0.0, 4.0);
	out.albedo = textureSampleLevel(blockTextures, smoothSampler, in.uv, in.layer, lodMip);
	let speckleWorld = in.relative + frame.wrapped.xyz;
	let footprint = max(length(dpdx(speckleWorld)), length(dpdy(speckleWorld)));
	if (material.clear.z <= 0.0)
	{
		out.albedo = vec4f(lod_speckle(out.albedo.rgb, speckleWorld, n, cellScale, footprint), out.albedo.a);
	}
	let detail = textureSampleLevel(materialTextures, blockSampler, in.uv, in.layer, lodMip);
	out.roughness = detail.b;
	out.emission = detail.a;
	out.height = 0.5;
	out.splash = 0.0;
	var tilt = vec2f(0.0);
	let waves = material.clear.z;
	let world = in.relative + frame.wrapped.xyz;
	let p = select(vec2f(world.x + world.z, -world.y), world.xz, abs(n.y) >= 0.5);
	let dx = dpdx(p);
	let dy = dpdy(p);
	if (waves > 0.0)
	{
		let t = frame.time.x;
		let scale = material.clear.w;
		let viewDir = normalize(in.relative);
		let swell = wave_swell(p, dx, dy, t, scale);
		let a = wave(p, dx, dy, scale, vec2f(t * 0.021, t * 0.013), 0.27, in.layer);
		let b = wave(p, dx, dy, scale * 0.43, vec2f(-t * 0.017, t * 0.029), 1.01, in.layer);
		tilt = (a * 0.40 + b * 0.32 + swell.xy * 0.45) * waves;
		tilt *= mix(0.25, 1.0, smoothstep(0.02, 0.35, abs(dot(viewDir, n))));
		out.height = swell.z;
	}
	else if (precipitation_anywhere())
	{
		weather_on_ground(&out, in, n, p, 1e9, false);
	}
	out.tilt = tilt;
	out.normal = n;
	if (tilt.x != 0.0 || tilt.y != 0.0)
	{
		let basis = tangent_basis(in.faceId, in.section);
		out.normal = normalize(n + basis.tangent * tilt.x + basis.bitangent * tilt.y);
	}
	return out;
}

// Animated raindrop ripple rings and impact splashes on water: returns (slopeX, slopeZ, splashHighlight).
fn rain_hash(cell: vec2i, seed: u32) -> vec3f
{
	var h = bitcast<u32>(cell.x) * 374761393u + bitcast<u32>(cell.y) * 668265263u + seed * 1442695041u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	h = h ^ (h >> 16u);
	return vec3f(f32(h & 1023u), f32((h >> 10u) & 1023u), f32((h >> 20u) & 1023u)) * (1.0 / 1023.0);
}

fn rain_layer(p: vec2f, t: f32, scale: f32, speed: f32, seed: u32) -> vec3f
{
	let q = p * scale;
	let base = vec2i(floor(q - 0.5));
	var slope = vec2f(0.0);
	var splash = 0.0;
	for (var dy = 0; dy <= 1; dy++)
	{
		for (var dx = 0; dx <= 1; dx++)
		{
			let cell = base + vec2i(dx, dy);
			let rnd = rain_hash(cell, seed);
			let cycle = t * speed + rnd.z;
			let cycleId = u32(floor(cycle));
			let age = fract(cycle);
			// Re-randomise drop position each splash cycle so rings do not repeat at the exact same spot.
			let posRnd = rain_hash(cell, seed + cycleId * 7919u);
			let centre = vec2f(cell) + vec2f(0.25) + posRnd.xy * 0.5;
			let diff = q - centre;
			let d = length(diff);
			let radius = age * 0.44;
			let ringDist = d - radius;
			let life = (1.0 - age) * (1.0 - age) * smoothstep(0.0, 0.05, age);
			let env = exp(-ringDist * ringDist * 130.0) * life;
			if (env > 0.002)
			{
				let dir = diff / max(d, 1e-4);
				slope += dir * (sin(ringDist * 38.0) * env);
				splash += max(cos(ringDist * 26.0), 0.0) * env * 0.45;
			}
			// Brief bright pinpoint crown right at drop impact.
			let impact = (1.0 - smoothstep(0.0, 0.065, d)) * (1.0 - smoothstep(0.0, 0.14, age));
			splash += impact * 1.1;
		}
	}
	return vec3f(slope, splash);
}

// Surface evaluation for translucent faces (water with full parallax + multi-octave waves, or glass panes).
fn surface_translucent(in: VoxelOut, n: vec3f) -> Surface
{
	let material = materials[in.layer];
	var out: Surface;
	let waves = material.clear.z;
	let isWaterVolume = waves > 0.0 && any(material.absorption.xyz > vec3f(0.0));
	let dUdx = dpdx(in.uv);
	let dUdy = dpdy(in.uv);
	var detailRg = vec2f(0.5);
	if (isWaterVolume)
	{
		out.albedo = vec4f(1.0);
		out.roughness = 0.04;
		out.emission = 0.0;
	}
	else
	{
		out.albedo = textureSampleGrad(blockTextures, blockSampler, in.uv, in.layer, dUdx, dUdy);
		let detailSample = textureSampleGrad(materialTextures, smoothSampler, in.uv, in.layer, dUdx, dUdy);
		detailRg = detailSample.rg;
		out.roughness = detailSample.b;
		out.emission = detailSample.a;
	}
	out.height = 0.5;
	out.splash = 0.0;
	let dist = length(in.relative);
	let normalFade = 1.0 - smoothstep(40.0, 140.0, dist);
	var tilt = (detailRg * 2.0 - 1.0) * material.surface.z * normalFade;
	let world = in.relative + frame.wrapped.xyz;
	let p = select(vec2f(world.x + world.z, -world.y), world.xz, abs(n.y) >= 0.5);
	let dx = dpdx(p);
	let dy = dpdy(p);
	if (waves > 0.0)
	{
		let t = frame.time.x;
		let scale = material.clear.w;
		let viewDir = normalize(in.relative);
		let dispFade = 1.0 - smoothstep(16.0, 48.0, dist);
		var pWave = p;
		var swell = wave_swell(pWave, dx, dy, t, scale);
		if (dispFade > 0.0)
		{
			let basis = tangent_basis(in.faceId, in.section);
			let viewTangent = vec2f(dot(viewDir, basis.tangent), dot(viewDir, basis.bitangent));
			let viewN = max(abs(dot(viewDir, n)), 0.25);
			let stepShift = (viewTangent / viewN) * (0.18 * waves * dispFade);
			for (var i = 0; i < 2; i++)
			{
				pWave = p - (swell.z - 0.5) * stepShift;
				swell = wave_swell(pWave, dx, dy, t, scale);
			}
		}
		let a = wave(pWave, dx, dy, scale, vec2f(t * 0.021, t * 0.013), 0.27, in.layer);
		let b = wave(pWave, dx, dy, scale * 0.43, vec2f(-t * 0.017, t * 0.029), 1.01, in.layer);
		var waveTilt = a * 0.40 + b * 0.32 + swell.xy * 0.45;
		let cFade = 1.0 - smoothstep(45.0, 80.0, dist);
		if (cFade > 0.0)
		{
			waveTilt += wave(pWave, dx, dy, scale * 0.17, vec2f(t * 0.043, -t * 0.037), -0.64, in.layer) * (0.24 * cFade);
		}
		let dFade = 1.0 - smoothstep(28.0, 52.0, dist);
		if (dFade > 0.0)
		{
			waveTilt += wave(pWave, dx, dy, scale * 0.07, vec2f(-t * 0.061, -t * 0.053), 1.82, in.layer) * (0.16 * dFade);
		}
		tilt = waveTilt * waves;
		tilt *= mix(0.25, 1.0, smoothstep(0.02, 0.35, abs(dot(viewDir, n))));
		out.height = swell.z;
		// Expanding raindrop ripples and impact splashes on open-sky water during rain (none during snow or under cover).
		let here = precipitation_at(in.relative.xz);
		let rain = here.x * (1.0 - here.y) * weather_reach(in, n)
			* (1.0 - smoothstep(22.0, 56.0, dist));
		if (isWaterVolume && rain > 0.005 && abs(n.y) > 0.5)
		{
			let r1 = rain_layer(p, t, 0.85, 1.15, 17u);
			let r2 = rain_layer(rotate_2d(p, 0.8, 0.6), t, 1.35, 1.45, 53u);
			let r2Slope = rotate_2d(r2.xy, 0.8, -0.6);
			tilt += (r1.xy + r2Slope * 0.75) * (0.42 * rain);
			out.splash = clamp((r1.z + r2.z * 0.75) * rain, 0.0, 1.0);
		}
	}
	out.tilt = tilt;
	out.normal = n;
	if (tilt.x != 0.0 || tilt.y != 0.0)
	{
		let basis = tangent_basis(in.faceId, in.section);
		out.normal = normalize(n + basis.tangent * tilt.x + basis.bitangent * tilt.y);
	}
	return out;
}

fn luminance(c: vec3f) -> f32
{
	return dot(c, vec3f(0.2126, 0.7152, 0.0722));
}

// Light falling on a point from everything but the sun's direct light and reflections: the sky (by sky light and
// ambient occlusion), block light, and point lights. `quadNormal` is the un-perturbed face normal for shadow biasing.
fn diffuse_light(in: VoxelOut, quadNormal: vec3f, n: vec3f, occlusion: f32) -> vec3f
{
	let hemisphere = mix(0.45, 1.0, n.y * 0.5 + 0.5);
	let sky = frame.ambient.rgb * hemisphere * occlusion * sky_light_factor(in.light.w);
	let ambient = indirect_light(in.relative, quadNormal, n, sky, occlusion);
	let block = in.light.rgb;
	let voxelGate = smoothstep(0.0, 0.06, max(block.r, max(block.g, block.b)));
	let points = point_lighting_shaded_geom(in.relative, quadNormal, n, voxelGate);
	let blockLight = block_light_radiance(block) * mix(0.5, 1.0, in.ambient) * points.w;
	return ambient + blockLight + points.rgb;
}

// The sun's direct light reaching a point (its shadow, and none where the sky cannot be seen).
// Snapped to the 16x16 block-texture texel grid so every fragment in a texture pixel shares one shadow sample.
fn sun_reach(in: VoxelOut, n: vec3f, dist: f32) -> vec3f
{
	let facing = dot(n, frame.sunDirection.xyz);
	if (facing <= 0.0) { return vec3f(0.0); }
	let texelUv = (floor(in.uv * 16.0) + 0.5) / 16.0;
	let uvDelta = texelUv - in.uv;
	// Fade texel snapping out with distance so minified faces do not jump discontinuously across texels.
	let snapWeight = 1.0 - smoothstep(16.0, 48.0, dist);
	var snappedRelative = in.relative;
	if (snapWeight > 0.0)
	{
		let basis = tangent_basis(in.faceId, in.section);
		snappedRelative += (basis.tangent * uvDelta.x + basis.bitangent * uvDelta.y) * snapWeight;
	}
	return sun_light(snappedRelative, in.normal) * smoothstep(0.05, 0.45, in.light.w);
}

fn shade_voxel_opaque(in: VoxelOut, quadNormal: vec3f, s: Surface, dist: f32, viewDir: vec3f) -> SceneSurface
{
	let material = materials[in.layer];
	let metalness = material.surface.x;
	let n = s.normal;
	let v = -viewDir;
	let nv = max(dot(n, v), 1e-4);
	let occlusion = 0.2 + 0.8 * in.ambient * in.ambient;
	let albedo = s.albedo.rgb;
	let diffuseColour = albedo * (1.0 - metalness);
	let f0 = mix(vec3f(material.surface.y), albedo, metalness);
	let roughness = clamp(s.roughness, 0.03, 1.0);

	let sun = frame.sunDirection.xyz;
	let geomNl = dot(in.normal, sun);
	var colour = vec3f(0.0);
	if (geomNl > 0.0)
	{
		// Grazing-angle horizon self-shadowing: soften normal-map tilt and fade direct sun smoothly as the sun
		// skims the geometric surface, preventing harsh noisy bright/dark texel contrast at dawn and dusk.
		let horizonFade = smoothstep(0.0, 0.28, geomNl);
		let sunN = normalize(mix(in.normal, n, mix(0.22, 1.0, horizonFade)));
		let reach = sun_reach(in, sunN, dist) * smoothstep(0.0, 0.14, geomNl) * (1.0 - s.shade);
		if (any(reach > vec3f(0.0)))
		{
			let nl = max(dot(sunN, sun), 0.0);
			colour += frame.sunColour.rgb * reach * (diffuseColour * nl * mix(0.55, 1.0, in.ambient)
				+ ggx_specular(sunN, v, sun, roughness, f0));
		}
	}
	colour += diffuseColour * diffuse_light(in, quadNormal, n, occlusion);
	// The sky reflected, fading out on rough surfaces (screen-space reflections replace it where they find something).
	let skyLight = sky_light_factor(in.light.w);
	let envFresnel = fresnel_schlick_rough(nv, f0, roughness);
	let gloss = (1.0 - roughness) * (1.0 - roughness);
	let reflectance = envFresnel * gloss * occlusion;
	let r = reflect(viewDir, n);
	colour += sky_colour(r) * skyLight * reflectance;
	colour += albedo * s.emission * material.surface.w;

	var out: SceneSurface;
	out.colour = vec4f(apply_fog(colour, in.relative), 1.0);
	out.surface = vec4f(encode_normal(n), roughness, luminance(reflectance));
	out.motion = vec4f(motion_vector(in.current, in.previous), in.light.w, 0.0);
	return out;
}

// Smooth value noise (0..1) over a plane of texels at continuous coordinates, in lumps `size` texels across.
fn relief_lumps_smooth(wu: f32, wv: f32, plane: i32, size: f32) -> f32
{
	let p = vec2f(wu, wv) / size;
	let i = vec2i(floor(p));
	let f = fract(p);
	let s = f * f * (3.0 - 2.0 * f);
	return mix(
		mix(lattice_hash(vec3i(i.x, i.y, plane)), lattice_hash(vec3i(i.x + 1, i.y, plane)), s.x),
		mix(lattice_hash(vec3i(i.x, i.y + 1, plane)), lattice_hash(vec3i(i.x + 1, i.y + 1, plane)), s.x), s.y);
}

// Smooth continuous wear value (0..1) matching relief_face_height's broad + mid octaves (for clumpy materials).
fn relief_wear_smooth(wu: f32, wv: f32, plane: i32, grain: f32) -> f32
{
	let b1 = relief_lumps_smooth(wu, wv, plane, 6.0);
	let b2 = relief_lumps_smooth(wu + 1013.0, wv - 2087.0, plane, 2.5);
	let wBroad = mix(0.80, 0.55, grain);
	let n = b1 * wBroad + b2 * (1.0 - wBroad);
	let cut = mix(0.48, 0.44, grain);
	return clamp((n - cut) / max(1.0 - cut, 0.01), 0.0, 1.0);
}

// Cheap procedural approximation of relief beyond relief_near (calibrated against the marched relief's average): clumpy materials keep their broad/mid pit footprints,
// while high-grain noisy materials transition into fine, footprint-filtered micro-roughness without macro dark blotches.
struct DistantRelief
{
	normal: vec3f,	// in the relief's space (relief_to_world)
	ambient: f32,
	shade: f32,	// as Surface's: below 0 where the lumps' sunlit walls face the viewer
};

fn relief_distant(in: VoxelOut, material: Material, dist: f32, uvGrad: vec4f) -> DistantRelief
{
	var out: DistantRelief;
	let space = enter_relief(in);
	out.normal = space.normal;
	out.ambient = 1.0;
	out.shade = 0.0;
	let noiseAmp = clamp(material.relief.z, 0.0, 1.0);
	let distFade = (1.0 - smoothstep(56.0, 125.0, dist)) * noiseAmp;
	if (distFade <= 0.001 || material.relief.x <= 0.0) { return out; }

	let res = i32(textureDimensions(blockTextures).x);
	let resF = f32(res);
	let axis = in.faceId / 2u;
	let u = (axis + 1u) % 3u;
	let v = (axis + 2u) % 3u;
	let local = space.local;
	let plane = (reliefOrigin[axis] + i32(round(local[axis]))) * 8 + i32(in.faceId);
	let wu = f32(reliefOrigin[u] * res) + local[u] * resF;
	let wv = f32(reliefOrigin[v] * res) + local[v] * resF;

	var axisU = vec3f(0.0);
	axisU[u] = 1.0;
	var axisV = vec3f(0.0);
	axisV[v] = 1.0;

	let grain = clamp(material.relief.w, 0.0, 1.0);
	let grainFactor = smoothstep(0.35, 0.85, grain);
	let clumpFactor = 1.0 - grainFactor;
	let depthScale = clamp(material.relief.x * 0.5, 0.75, 1.25);

	var tilt = vec2f(0.0);
	var amb = 1.0;
	var shade = 0.0;
	var gain = 1.0;

	// Broad/mid clumpy pits (stone, dirt, soil sides): preserve exact pit footprints across the LoD transition.
	if (clumpFactor > 0.001)
	{
		let thresh = 1.0 / (material.relief.x + 1.0);
		let w0 = relief_wear_smooth(wu, wv, plane, grain) * noiseAmp;
		let wu1 = relief_wear_smooth(wu + 1.0, wv, plane, grain) * noiseAmp;
		let wv1 = relief_wear_smooth(wu, wv + 1.0, plane, grain) * noiseAmp;
		let p0 = smoothstep(thresh - 0.07, thresh + 0.11, w0);
		let pu1 = smoothstep(thresh - 0.07, thresh + 0.11, wu1);
		let pv1 = smoothstep(thresh - 0.07, thresh + 0.11, wv1);
		let du = pu1 - p0;
		let dv = pv1 - p0;
		let cf = distFade * clumpFactor;
		tilt += vec2f(du, dv) * (1.25 * cf);
		let rim = clamp(length(vec2f(du, dv)) * 1.5, 0.0, 1.0);
		amb *= mix(1.0, (1.0 - 0.16 * p0 * depthScale) * (1.0 - 0.20 * rim), cf);
		shade = max(shade, clamp((p0 * 0.82 + rim * 0.35) * cf, 0.0, 0.92));
	}

	// Fine high-grain surfaces (grass tops, gravel): match the marched relief's average light even when individual
	// 1-texel lumps become sub-pixel, with two footprint-filtered fine octaves so distant grass stays visibly noisy and
	// textured without shimmering. The constants are fitted to the marched relief from several heights and suns (see the
	// ReliefHandOffKeepsNoisyFloorBrightnessSteady test).
	if (grainFactor > 0.001)
	{
		let viewDir = space.viewDir;
		let viewUp = abs(dot(viewDir, space.normal));
		// How much of what is seen is the lumps' walls facing the viewer rather than their tops: most of it at a shallow
		// angle.
		let wallFrac = 0.62 * (1.0 - smoothstep(0.04, 0.4, viewUp));
		let depthFactor = clamp(material.relief.x / 3.0, 0.35, 1.0);
		let wall = wallFrac * depthFactor;
		// Those walls face back along the view, across the face.
		let toViewer = -viewDir - space.normal * dot(-viewDir, space.normal);
		let wallNormal = toViewer / max(length(toViewer), 1e-4);

		let texelFootprint = max(length(uvGrad.xy), length(uvGrad.zw)) * resF;
		let fineFilter1 = 1.0 - smoothstep(1.0, 3.2, texelFootprint);
		let fineFilter2 = 1.0 - smoothstep(2.0, 5.8, texelFootprint);
		let gf = distFade * grainFactor;

		// Fine 1.5-texel tuft noise + 2.8-texel clump noise, each filtered at its own scale.
		let f1 = relief_lumps_smooth(wu + 313.0, wv - 617.0, plane + 17, 1.5);
		let f1u = relief_lumps_smooth(wu + 314.0, wv - 617.0, plane + 17, 1.5);
		let f1v = relief_lumps_smooth(wu + 313.0, wv - 616.0, plane + 17, 1.5);
		let f2 = relief_lumps_smooth(wu - 491.0, wv + 823.0, plane + 53, 2.8);
		let f2u = relief_lumps_smooth(wu - 490.0, wv + 823.0, plane + 53, 2.8);
		let f2v = relief_lumps_smooth(wu - 491.0, wv + 824.0, plane + 53, 2.8);

		let du = (f1u - f1) * fineFilter1 * 0.70 + (f2u - f2) * fineFilter2 * 0.55;
		let dv = (f1v - f1) * fineFilter1 * 0.70 + (f2v - f2) * fineFilter2 * 0.55;
		tilt += vec2f(du, dv) * (2.2 * gf);

		let dip1 = (smoothstep(0.24, 0.76, f1) - 0.5) * fineFilter1;
		let dip2 = (smoothstep(0.26, 0.78, f2) - 0.5) * fineFilter2;
		let dipVar = dip1 * 0.65 + dip2 * 0.50;

		// The sun on the tops and on the walls facing the viewer, as a share of what the flat face would get: more than
		// all of it where the sun is behind the viewer, lighting the walls, little where it is ahead.
		let sun = space.sun;
		let topNl = max(dot(space.normal, sun), 0.0);
		let wallNl = max(dot(wallNormal, sun), 0.0);
		// The tops shade each other more as the sun sinks, and more of those shadows are seen where they fall across the
		// view than along it (behind the lumps casting them), and seen from above.
		let steep = smoothstep(0.05, 0.45, viewUp);
		let sunAcross = sun - space.normal * dot(sun, space.normal);
		let lateral = abs(dot(sunAcross, cross(space.normal, wallNormal))) / max(length(sunAcross), 1e-4);
		let topLit = max(1.0 - (0.25 + 0.7 * lateral + 0.42 * steep) * depthFactor * (1.0 - topNl), 0.0);
		let seen = (1.0 - wall) * topNl * topLit + wall * wallNl;
		// Looking down more steeply, the pits between the lumps and their shadows are seen too.
		let pits = 1.0 - 0.38 * depthFactor * steep;
		let sunRatio = clamp(seen / max(topNl, 0.05), 0.0, 2.5) * pits * (1.0 - dipVar * 0.45);

		// Diffuse sky/ambient loss from vertical walls and micro-pits.
		let meanAmb = mix(1.0 - 0.12 * depthFactor, 0.4, wall);

		amb *= mix(1.0, clamp(meanAmb - dipVar * 0.22 * depthFactor, 0.58, 1.0), gf);
		gain = mix(1.0, sunRatio, gf);
	}

	out.normal = normalize(space.normal + axisU * tilt.x + axisV * tilt.y);
	out.ambient = amb;
	out.shade = 1.0 - (1.0 - shade) * gain;
	return out;
}

// Depth-only relief pre-pass (used with ColorWriteMask::None): discards pixels carved away by open beveled edges so
// the following fs_voxel_opaque pass can run with Equal-Z, no discard, and full hardware early-Z rejection.
@fragment
fn fs_voxel_relief_depth(drawn: VoxelIdOut)
{
	let in = voxel_at(drawn.position, drawn.id, vec3f(0.0));
	let dist = length(in.relative);
	let material = materials[in.layer];
	if (material_has_relief(material) && dist < relief_far(material) && relief_section(in.section))
	{
		if (!relief_hit(in, material)) { discard; }
	}
}

// A face as it is lit with SceneEnvironment::softVoxelNormals: its normal turned to point away from the middle of the solid
// voxels round the point (nearer ones counting more), so it changes smoothly from face to face, as on a smooth body. Only
// inside the indirect light volume, which knows the voxels.
fn softened(in: VoxelOut) -> VoxelOut
{
	let away = max(abs(in.relative.x), max(abs(in.relative.y), abs(in.relative.z)));
	let strength = frame.blockLightShape.w * (1.0 - smoothstep(38.0, 47.0, away));
	if (strength <= 0.0 || frame.indirectOffset.w < 0.5) { return in; }
	const reach = 2.0;
	let p = in.relative + frame.indirectOffset.xyz;
	let first = vec3i(floor(p - reach));
	var sum = vec3f(0.0);
	for (var z = 0; z < 5; z++)
	{
		for (var y = 0; y < 5; y++)
		{
			for (var x = 0; x < 5; x++)
			{
				let cell = first + vec3i(x, y, z);
				let offset = p - (vec3f(cell) + 0.5);
				let near = 1.0 - dot(offset, offset) / (reach * reach);
				if (near <= 0.0 || !relief_solid(cell)) { continue; }
				sum += offset * (near * near);
			}
		}
	}
	var out = in;
	if (dot(sum, sum) > 1e-4) { out.normal = normalize(mix(in.normal, normalize(sum), strength * 0.9)); }
	return out;
}

// Unit-scale solid opaque faces: no discard, enabling full hardware early-Z rejection on front-to-back terrain draws
// (and Equal-Z shading after fs_voxel_relief_depth when relief is active).
@fragment
fn fs_voxel_opaque(drawn: VoxelIdOut) -> SceneSurface
{
	let in = voxel_at(drawn.position, drawn.id, vec3f(0.0));
	let dist = length(in.relative);
	let viewDir = in.relative / max(dist, 1e-6);
	let grad = vec4f(dpdx(in.uv), dpdy(in.uv));
	let plane = surface_plane(in, in.normal);
	let planeGrad = vec4f(dpdx(plane), dpdy(plane));
	// Relief close by, on faces the indirect light volume covers of unrotated unit-scale meshes (the terrain), and on
	// meshes with their own occupancy.
	let material = materials[in.layer];
	let hasRelief = material_has_relief(material) && relief_section(in.section);
	if (!hasRelief || dist >= 125.0)
	{
		let soft = softened(in);
		return shade_voxel_opaque(soft, in.normal, surface_opaque(soft, soft.normal, dist, grad, planeGrad), dist, viewDir);
	}
	// The marched relief close by, the distant approximation further out. Between them each texel of the face takes one
	// or the other, the marched relief ever fewer of them. Blending the two instead brightens the band between: blended
	// normals turn the marched walls (most of what a shallow view sees) towards the sky and the sun, and even blended
	// colours lose the marched relief's contrast, which the tone curve turns into extra brightness.
	let nearWeight = 1.0 - smoothstep(relief_near(material), relief_far(material), dist);
	var marched = nearWeight >= 1.0;
	if (nearWeight > 0.0 && !marched)
	{
		// The texel (just inside the face), in world texels.
		let res = i32(textureDimensions(blockTextures).x);
		let space = enter_relief(in);
		let texel = reliefOrigin * res + vec3i(floor((space.local - space.normal * 0.01) * f32(res)));
		marched = lattice_hash(texel + vec3i(0, 0, 7121)) < nearWeight;
	}
	var face = in;
	var shade = 0.0;
	if (marched)
	{
		let r = relief_march(in, material);
		face.uv = r.uv;
		face.normal = relief_to_world(in.section, r.normal);
		face.ambient = in.ambient * (1.0 - 0.06 * r.depth) * select(1.0, 0.8, dot(face.normal, in.normal) < 0.5);
		shade = r.shade;
	}
	else if (material.relief.x > 0.0)
	{
		let d = relief_distant(in, material, dist, grad);
		face.normal = relief_to_world(in.section, d.normal);
		face.ambient *= d.ambient;
		shade = d.shade;
	}
	var s = surface_opaque(face, face.normal, dist, grad, planeGrad);
	s.shade = shade;
	return shade_voxel_opaque(face, in.normal, s, dist, viewDir);
}

// Where a material's marched relief begins handing off to the distant approximation, and where it is done (blocks).
fn relief_near(m: Material) -> f32
{
	return m.reliefExtra.w;
}

fn relief_far(m: Material) -> f32
{
	return m.reliefExtra.w * 1.8 + 1e-3;
}

// Lean shading for scaled (distant LoD) terrain: skips point lights, skips GGX on matte terrain, uses a fast sky
// gradient for environment reflection instead of a second full sky_colour + twilight_glow evaluation.
fn shade_voxel_scaled(in: VoxelOut, s: Surface, lodFactor: f32) -> SceneSurface
{
	let material = materials[in.layer];
	let isWater = material.clear.z > 0.0;
	let terrainLod = select(lodFactor, 0.0, isWater);
	let metalness = material.surface.x;
	let n = s.normal;
	let shadeN = normalize(mix(n, normalize(n * 0.5 + vec3f(0.0, 0.85, 0.0)), terrainLod * 0.72));
	let ambient = mix(in.ambient, 0.9, terrainLod);
	let viewDir = normalize(in.relative);
	let v = -viewDir;
	let nv = max(dot(n, v), 1e-4);
	let occlusion = 0.2 + 0.8 * ambient * ambient;
	let albedo = s.albedo.rgb;
	let diffuseColour = albedo * (1.0 - metalness);
	let f0 = mix(vec3f(material.surface.y), albedo, metalness);
	let roughness = clamp(s.roughness, 0.03, 1.0);

	let sun = frame.sunDirection.xyz;
	var colour = vec3f(0.0);
	let nl = dot(shadeN, sun);
	if (nl > 0.0)
	{
		let reach = sun_light(in.relative, in.normal) * smoothstep(0.05, 0.45, in.light.w);
		if (any(reach > vec3f(0.0)))
		{
			colour += frame.sunColour.rgb * reach * (diffuseColour * nl * mix(0.55, 1.0, ambient));
			if (isWater)
			{
				let rawSpec = ggx_specular(n, v, sun, roughness, f0) * frame.sunColour.rgb * reach;
				colour += rawSpec / (1.0 + rawSpec * 0.85);
			}
		}
	}
	let skyLight = sky_light_factor(in.light.w);
	let hemisphere = mix(0.45, 1.0, shadeN.y * 0.5 + 0.5);
	let sky = frame.ambient.rgb * hemisphere * occlusion * skyLight;
	let block = in.light.rgb;
	let blockLight = block_light_radiance(block) * mix(0.5, 1.0, in.ambient);
	colour += diffuseColour * (sky + blockLight);

	let envFresnel = fresnel_schlick_rough(nv, f0, roughness);
	let gloss = (1.0 - roughness) * (1.0 - roughness);
	let reflectance = envFresnel * gloss * occlusion;
	let r = reflect(viewDir, n);
	var envSky = mix(frame.skyHorizon.rgb, frame.skyZenith.rgb, sqrt(clamp(r.y, 0.0, 1.0)));
	if (isWater || roughness < frame.lighting.w) { envSky = sky_colour(r); }
	colour += envSky * skyLight * reflectance;
	colour += albedo * s.emission * material.surface.w;

	var out: SceneSurface;
	out.colour = vec4f(apply_fog(colour, in.relative), 1.0);
	out.surface = vec4f(encode_normal(n), roughness, luminance(reflectance));
	// w: how far this is a coarse distant cell (scene_ssao.wgsl darkens only those, as the baked AO is mostly off for them).
	out.motion = vec4f(motion_vector(in.current, in.previous), in.light.w, lodFactor);
	return out;
}

// 4x4 Bayer matrix, 0..15/16.
fn bayer4(pixel: vec2f) -> f32
{
	let m = array<f32, 16>(0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
	let p = vec2u(pixel) & vec2u(3u);
	return m[p.y * 4u + p.x] / 16.0;
}

// How far inside a rectangle {min x, max x, min z, max z} a point is (negative outside).
fn rect_depth(r: vec4f, p: vec2f) -> f32
{
	return min(min(p.x - r.x, r.y - p.x), min(p.y - r.z, r.w - p.y));
}

// Scaled (coarse LoD) solid opaque faces: single coarse mip fetch, hardware early-Z (except for meshes dithering across
// a crossfade band, see VoxelRenderer::DrawFade). No pre-pass of their own: they hide little of each other, and drawing
// them twice costs more than it saves.
@fragment
fn fs_voxel_scaled(drawn: VoxelIdOut) -> SceneSurface
{
	let in = voxel_at(drawn.position, drawn.id, vec3f(0.0));
	let fade = sections[in.section];
	if (fade.boundsMin.w > 0.0 || fade.boundsMax.w > 0.0)
	{
		// The finer mesh keeps a pixel where its share beats the pattern, the coarser one where it does not: no gaps and no
		// doubled pixels.
		let pattern = bayer4(in.position.xy) + 0.001;
		let ground = in.relative.xz;
		if (fade.boundsMin.w > 0.0 && clamp(rect_depth(fade.fadeOut, ground) / fade.boundsMin.w, 0.0, 1.0) <= pattern) { discard; }
		if (fade.boundsMax.w > 0.0 && clamp(rect_depth(fade.fadeIn, ground) / fade.boundsMax.w, 0.0, 1.0) > pattern) { discard; }
	}
	let cellScale = length(sections[in.section].model[0].xyz);
	let lodFactor = smoothstep(1.0, 4.0, cellScale);
	let s = surface_scaled(in, in.normal, cellScale);
	return shade_voxel_scaled(in, s, lodFactor);
}

// Depth-only pre-pass of cut-out faces: only drops their clear texels, by the same sample fs_voxel_cutout shades with.
@fragment
fn fs_voxel_cutout_depth(in: VoxelOut)
{
	if (textureSampleGrad(blockTextures, blockSampler, in.uv, in.layer, dpdx(in.uv), dpdy(in.uv)).a < 0.5) { discard; }
}

// Cut-out faces after their pre-pass: whatever is left at its depth is solid.
@fragment
fn fs_voxel_cutout_equal(in: VoxelOut) -> SceneSurface
{
	let dist = length(in.relative);
	let viewDir = in.relative / max(dist, 1e-6);
	let plane = surface_plane(in, in.normal);
	let grad = vec4f(dpdx(in.uv), dpdy(in.uv));
	let planeGrad = vec4f(dpdx(plane), dpdy(plane));
	let soft = softened(in);
	return shade_voxel_opaque(soft, in.normal, surface_opaque(soft, soft.normal, dist, grad, planeGrad), dist, viewDir);
}

// Cut-out faces (leaves, cross plants) without a pre-pass: drops clear texels after solid terrain has populated the
// depth buffer.
@fragment
fn fs_voxel_cutout(in: VoxelOut) -> SceneSurface
{
	return shade_cutout(in);
}

@fragment
fn fs_voxel_far_cutout(drawn: VoxelSwayIdOut) -> SceneSurface
{
	return shade_cutout(voxel_at(drawn.position, drawn.id, drawn.sway));
}

fn shade_cutout(in: VoxelOut) -> SceneSurface
{
	let dist = length(in.relative);
	let viewDir = in.relative / max(dist, 1e-6);
	let plane = surface_plane(in, in.normal);
	let s = surface_opaque(in, in.normal, dist, vec4f(dpdx(in.uv), dpdy(in.uv)), vec4f(dpdx(plane), dpdy(plane)));
	if (s.albedo.a < 0.5) { discard; }
	return shade_voxel_opaque(in, in.normal, s, dist, viewDir);
}

// Smooth 2D value noise for world-anchored shoreline foam breakup and shallow-water caustics.
fn shore_hash(p: vec2i) -> f32
{
	var h = bitcast<u32>(p.x) * 374761393u + bitcast<u32>(p.y) * 668265263u + 1442695041u;
	h = (h ^ (h >> 13u)) * 1274126177u;
	return f32((h ^ (h >> 16u)) & 0xFFFFu) * (1.0 / 65535.0);
}

fn shore_noise(p: vec2f) -> f32
{
	let cell = vec2i(floor(p));
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	let a = shore_hash(cell);
	let b = shore_hash(cell + vec2i(1, 0));
	let c = shore_hash(cell + vec2i(0, 1));
	let d = shore_hash(cell + vec2i(1, 1));
	return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// Translucent faces (water, glass): the opaque scene behind is refracted through the surface and tinted (thin panes by
// their colour, bodies by absorption over their depth), the scene is reflected (screen-space, else the sky), and the
// sun glints. The result is blended with the colour already in the target by the share of the scene that shows
// through, written so that where only the opaque scene lies behind (what was copied), the result is exact, and where
// another translucent surface lies behind, it still shows through.
@fragment
fn fs_voxel_translucent(in: VoxelOut) -> @location(0) vec4f
{
	let material = materials[in.layer];
	var geometric = in.normal;
	let distance = length(in.relative);
	let view = in.relative / max(distance, 1e-6);
	// Seen from behind (from under water), the surface faces the other way. A body's far side only shows from inside it:
	// from outside, its near side accounts for all of it.
	let behind = dot(geometric, view) > 0.0;
	let volume = any(material.absorption.xyz > vec3f(0.0));
	if (behind && volume && frame.wrapped.w < 0.5) { discard; }
	if (behind) { geometric = -geometric; }
	var s = surface_translucent(in, geometric);
	let n = s.normal;
	let v = -view;
	let nv = max(dot(n, v), 1e-4);
	let roughness = clamp(s.roughness, 0.02, 1.0);
	let ior = material.clear.x;
	let f0 = pow((ior - 1.0) / (ior + 1.0), 2.0);
	let fresnel = fresnel_schlick(nv, vec3f(f0)).x;
	let skyLight = sky_light_factor(in.light.w);

	// Where the surface and the scene behind it are on screen.
	let uv = in.position.xy * frame.screen.zw;
	let surfaceW = 1.0 / max(in.position.w, 1e-7);
	let behindW = scene_distance(uv);
	// The clouds in front of the surface are taken off the scene behind it here, and put over the result at the end.
	let cloudShare = cloud_share_before(in.relative, behindW / surfaceW);
	let cloudsInFront = clouds_before(uv, cloudShare);
	let straight = scene_colour_behind(uv, cloudShare);
	// The depth of the body behind the surface, along the view (bounded where it looks out at the sky).
	var depth = min(distance * max(behindW / surfaceW - 1.0, 0.0), 64.0);
	if (behind) { depth = min(distance, 64.0); }

	// Refraction: the view behind pushed by the surface's tilt (thin panes use a subtle pane-thickness offset so
	// they do not emboss distant translucent water).
	var refractedUv = uv;
	var refractedW = behindW;
	if (material.clear.y > 0.0)
	{
		let bendDepth = select(clamp(depth, 0.25, 2.0), 0.15, !volume);
		let bend = (n - geometric) * material.clear.y * bendDepth;
		let bentClip = frame.viewProjection * vec4f(in.relative + bend, 1.0);
		if (bentClip.w > 1e-4)
		{
			let candidateUv = clamp(bentClip.xy / bentClip.w * vec2f(0.5, -0.5) + 0.5, vec2f(0.0), vec2f(1.0));
			let candidateW = scene_distance(candidateUv);
			if (candidateW >= surfaceW)
			{
				refractedUv = candidateUv;
				refractedW = candidateW;
			}
		}
	}
	var refracted = straight;
	if (material.clear.y > 0.0 && any(refractedUv != uv))
	{
		refracted = scene_colour_behind(refractedUv, cloudShare);
	}
	var bodyDepth = min(distance * max(refractedW / surfaceW - 1.0, 0.0), 64.0);
	if (behind) { bodyDepth = depth; }

	let sun = frame.sunDirection.xyz;
	let reach = select(0.0, sun_visibility(in.relative, geometric) * smoothstep(0.05, 0.45, in.light.w), dot(n, sun) > 0.0);
	let ambient = indirect_light(in.relative, geometric, n, frame.ambient.rgb * skyLight, 1.0);
	let lightOnSurface = ambient + frame.sunColour.rgb * reach * max(dot(geometric, sun), 0.0)
		+ block_light_radiance(in.light.rgb);

	let t = frame.time.x;
	let worldPos = in.relative + frame.wrapped.xyz;
	let shoreFade = 1.0 - smoothstep(48.0, 120.0, distance);

	// Sunlit caustics dancing on shallow seabeds and riverbeds.
	if (volume && !behind && reach > 0.01 && bodyDepth < 3.5 && shoreFade > 0.0)
	{
		let bedXZ = (in.relative + view * bodyDepth).xz + frame.wrapped.xz;
		let cA = shore_noise(bedXZ * 1.9 + vec2f(t * 0.45, t * 0.25));
		let cB = shore_noise(bedXZ * 2.3 + vec2f(-t * 0.35, t * 0.40) + vec2f(7.3, 2.9));
		let caustic = pow(1.0 - abs(cA - cB), 5.0);
		let shallow = (1.0 - smoothstep(0.3, 3.5, bodyDepth)) * smoothstep(0.03, 0.25, bodyDepth);
		refracted += refracted * (frame.sunColour.rgb * caustic * reach * shallow * shoreFade * 0.32);
	}

	// What comes through: a body absorbs over its depth and scatters its own colour; a pane is tinted by its colour.
	let absorption = material.absorption.xyz;
	var transmittance: vec3f;
	var body: vec3f;
	if (volume)
	{
		transmittance = exp(-absorption * bodyDepth);
		body = refracted * transmittance + material.scatter.xyz * (1.0 - transmittance) * lightOnSurface;
	}
	else
	{
		transmittance = s.albedo.rgb;
		body = refracted * transmittance;
	}
	// A pane's cover (its frame) is lit like a solid surface.
	let cover = select(s.albedo.a, 0.0, volume);
	let coverColour = s.albedo.rgb * (diffuse_light(in, geometric, geometric, 0.2 + 0.8 * in.ambient * in.ambient)
		+ frame.sunColour.rgb * reach * max(dot(n, sun), 0.0));
	body = mix(body, coverColour, cover);

	// Shoreline foam: frothy contact edge where water meets land plus animated lapping ripple bands over shallow water.
	let shoreDepth = depth * mix(0.45, 1.0, abs(view.y));
	let waveDepth = max(shoreDepth + (s.height - 0.5) * 0.16 * material.clear.z, 0.0);
	var foamAmount = 0.0;
	if (volume && !behind && material.absorption.w > 0.0 && waveDepth < 1.3 && shoreFade > 0.0)
	{
		let n1 = shore_noise(worldPos.xz * 2.4 + vec2f(t * 0.22, -t * 0.16));
		let n2 = shore_noise(worldPos.xz * 5.6 + vec2f(-t * 0.31, t * 0.27));
		let foamNoise = n1 * 0.65 + n2 * 0.35;
		let contact = (1.0 - smoothstep(0.02, 0.28, waveDepth))
			* smoothstep(0.22, 0.62, foamNoise + (1.0 - smoothstep(0.0, 0.14, waveDepth)) * 0.55);
		let rippleWave = sin(waveDepth * 13.0 - t * 2.4 + foamNoise * 3.8);
		let rippleMask = (1.0 - smoothstep(0.10, 1.25, waveDepth)) * smoothstep(0.04, 0.16, waveDepth);
		let ripples = rippleMask * smoothstep(0.48, 0.86, rippleWave) * smoothstep(0.28, 0.68, foamNoise);
		foamAmount = clamp(material.absorption.w * (contact * 0.95 + ripples * 0.65) * shoreFade, 0.0, 1.0);
		body = mix(body, lightOnSurface * 0.92, foamAmount);
	}

	// Reflection: the scene where a ray finds it on screen, else the sky (and clouds on water), dimmed by sky light.
	let r = reflect(view, n);
	var skyRefl = sky_colour(r);
	if (volume && !behind)
	{
		let clouds = cloud_reflection(in.relative, r);
		skyRefl = skyRefl * (1.0 - clouds.a) + clouds.rgb;
	}
	var reflection = skyRefl * skyLight;
	if (frame.lighting.z > 0.5 && !behind)
	{
		// Water mirrors far islands too; other translucent surfaces (glass) only what is near.
		let hit = reflect_scene(in.relative + geometric * 0.05, geometric, r, volume, cloudShare, fresnel);
		reflection = mix(reflection, max(hit.rgb, vec3f(0.0)), hit.a);
	}
	let foamMatte = 1.0 - clamp(foamAmount + s.splash * 0.55, 0.0, 1.0) * 0.85;
	let rawSpecular = ggx_specular(n, v, sun, roughness, vec3f(f0)) * frame.sunColour.rgb * reach * select(1.0, 0.5, behind) * foamMatte;
	let specular = rawSpecular / (1.0 + rawSpecular * 0.85);
	let reflectAmount = select(fresnel, fresnel * 0.5, behind) * (1.0 - cover) * foamMatte;

	var colour = reflection * reflectAmount + body * (1.0 - reflectAmount) + specular * (1.0 - cover);
	if (s.splash > 0.005)
	{
		let splashCol = max(lightOnSurface, frame.skyHorizon.rgb * skyLight * 0.8) * 1.15;
		colour = mix(colour, splashCol, s.splash * 0.55);
	}
	colour += s.albedo.rgb * s.emission * material.surface.w;
	// The shore: the surface fades into what is behind it where the body is very shallow.
	let edge = select(smoothstep(0.0, 0.08, waveDepth), 1.0, behind || !volume);
	let fogT = fog_transmittance(in.relative);
	colour = max(mix(sky_colour(view), mix(straight, colour, edge), fogT), vec3f(0.0));

	// The share of the scene behind that shows through unrefracted (blended with the target), and the rest written
	// out, so a target holding exactly the copied scene ends up as `colour`.
	let through = (1.0 - edge) + edge * (1.0 - reflectAmount) * (1.0 - cover) * clamp(luminance(transmittance), 0.0, 1.0)
		* fogT;
	// (The target already holds the clouds in front, of which `through` is kept: the rest of them goes back on.)
	return vec4f((colour - straight * through) * (1.0 - cloudsInFront.a) + cloudsInFront.rgb * (1.0 - through), through);
}
