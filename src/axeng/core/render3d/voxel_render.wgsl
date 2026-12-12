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
	@builtin(position) position: vec4f,
	@location(0) relative: vec3f,
	@location(1) normal: vec3f,
	@location(2) uv: vec2f,
	@location(3) @interpolate(flat) layer: u32,
	@location(4) light: vec4f,	// block light rgb, sky light (0..1)
	@location(5) ambient: f32,
	@location(6) current: vec4f,	// unjittered clip positions now and last frame
	@location(7) previous: vec4f,
	@location(8) @interpolate(flat) faceId: u32,	// the quad's face and section, for the texture's u and v directions (tangent_basis)
	@location(9) @interpolate(flat) section: u32,
};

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
	let at = batched(vertex);
	var out: VoxelOut;
	if (at.x == no_section)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		return out;
	}
	out = expand(at.y, at.x);
	out.position = frame.viewProjection * vec4f(out.relative, 1.0);
	return out;
}

@vertex
fn vs_voxel_shadow_batched(@builtin(vertex_index) vertex: u32) -> VoxelOut
{
	let at = batched(vertex);
	var out: VoxelOut;
	if (at.x == no_section)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		return out;
	}
	out = expand(at.y, at.x);
	out.position = cascade.viewProjection * vec4f(out.relative, 1.0);
	return out;
}

@fragment
fn fs_voxel_shadow(in: VoxelOut)
{
	// Cut-out texels cast no shadow.
	if (textureSampleLevel(blockTextures, blockSampler, in.uv, in.layer, 0.0).a < 0.5) { discard; }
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
	let size = vec2f(f32(((lo >> 18u) & 31u) + 1u), f32(((lo >> 23u) & 31u) + 1u));
	let face = (lo >> 28u) & 7u;
	let ambient = hi & 255u;
	let layer = (hi >> 8u) & 0xFFFFu;
	let swayClass = (hi >> 24u) & 3u;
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
	}

	// Textures run along the world's vertical on side faces; the tangents follow the texture's u and v.
	var uv: vec2f;
	var tangent = vec3f(0.0);
	var bitangent = vec3f(0.0);
	if (isCross)
	{
		uv = vec2f(corner.x, -local.y);
		tangent = select(vec3f(0.7071, 0.0, 0.7071), vec3f(-0.7071, 0.0, 0.7071), face == 7u);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}
	else if (axis == 1u)
	{
		uv = local.xz;
		tangent = vec3f(1.0, 0.0, 0.0);
		bitangent = vec3f(0.0, 0.0, 1.0);
	}
	else if (axis == 0u)
	{
		uv = vec2f(local.z, -local.y);
		tangent = vec3f(0.0, 0.0, 1.0);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}
	else
	{
		uv = vec2f(local.x, -local.y);
		tangent = vec3f(1.0, 0.0, 0.0);
		bitangent = vec3f(0.0, -1.0, 0.0);
	}

	var light = vec4f(0.0, 0.0, 0.0, 1.0);
	if ((section.flags & 1u) != 0u)
	{
		let packed = quadLights[index];
		let word = select(packed.y, packed.x, cornerIndex < 2u);
		light = unpack_light(select(word >> 16u, word & 0xFFFFu, cornerIndex % 2u == 0u));
	}

	var relative = section.model * vec4f(local, 1.0);
	var previous = section.previousModel * vec4f(local, 1.0);
	if (swayClass != 0u && frame.wind.w > 0.5 && (section.flags & 2u) == 0u)
	{
		// Blown by the wind, fading out with distance; last frame's offset is taken at last frame's time, for motion vectors.
		let fade = 1.0 - smoothstep(64.0, 96.0, length(relative.xyz));
		if (fade > 0.0)
		{
			let world = relative.xyz + frame.wrapped.xyz;
			let height = clamp(local.y - base.y, 0.0, 1.0);
			relative = vec4f(relative.xyz + sway_offset(world, frame.time.x, height, swayClass) * fade, relative.w);
			previous = vec4f(previous.xyz + sway_offset(world, frame.time.x - frame.time.y, height, swayClass) * fade, previous.w);
		}
	}
	var out: VoxelOut;
	out.relative = relative.xyz;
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
};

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

// The surface at a fragment: its colour, and its normal from the material texture (scrolled waves for animated
// materials) in the face's tangent frame.
fn surface_at(in: VoxelOut, n: vec3f) -> Surface
{
	let material = materials[in.layer];
	var out: Surface;
	// Keep crisp nearest-neighbour texels up close; blend to 16x anisotropic trilinear when minified at distance
	// or grazing angles so far-away voxel terraces do not shimmer.
	let uvGrad = max(length(dpdx(in.uv)), length(dpdy(in.uv)));
	let farBlend = smoothstep(0.06, 0.14, uvGrad);
	let albedoNearest = textureSample(blockTextures, blockSampler, in.uv, in.layer);
	let albedoSmooth = textureSample(blockTextures, smoothSampler, in.uv, in.layer);
	out.albedo = mix(albedoNearest, albedoSmooth, farBlend);
	let detailNearest = textureSample(materialTextures, blockSampler, in.uv, in.layer);
	let detailSmooth = textureSample(materialTextures, smoothSampler, in.uv, in.layer);
	let useSmoothDetail = material.clear.y > 0.0 && material.clear.z <= 0.0;
	let detail = mix(detailNearest, detailSmooth, select(farBlend, 1.0, useSmoothDetail));
	out.roughness = detail.b;
	out.emission = detail.a;
	out.height = 0.5;
	let normalFade = 1.0 - smoothstep(40.0, 140.0, length(in.relative));
	var tilt = (detail.rg * 2.0 - 1.0) * material.surface.z * normalFade;
	// Where the world is, for waves (derivatives taken here, where every fragment of the quad runs).
	let world = in.relative + frame.wrapped.xyz;
	let p = select(vec2f(world.x + world.z, -world.y), world.xz, abs(n.y) >= 0.5);
	let dx = dpdx(p);
	let dy = dpdy(p);
	let waves = material.clear.z;
	if (waves > 0.0)
	{
		// Parallax heightfield displacement along the view ray, then four rotated wave octaves plus procedural swell.
		let t = frame.time.x;
		let scale = material.clear.w;
		let viewDir = normalize(in.relative);
		let basis = tangent_basis(in.faceId, in.section);
		let viewTangent = vec2f(dot(viewDir, basis.tangent), dot(viewDir, basis.bitangent));
		let viewN = max(abs(dot(viewDir, n)), 0.25);
		let dispFade = 1.0 - smoothstep(24.0, 96.0, length(in.relative));
		let stepShift = (viewTangent / viewN) * (0.18 * waves * dispFade);
		var pWave = p;
		var swell = wave_swell(pWave, dx, dy, t, scale);
		for (var i = 0; i < 4; i++)
		{
			pWave = p - (swell.z - 0.5) * stepShift;
			swell = wave_swell(pWave, dx, dy, t, scale);
		}
		let a = wave(pWave, dx, dy, scale, vec2f(t * 0.021, t * 0.013), 0.27, in.layer);
		let b = wave(pWave, dx, dy, scale * 0.43, vec2f(-t * 0.017, t * 0.029), 1.01, in.layer);
		let c = wave(pWave, dx, dy, scale * 0.17, vec2f(t * 0.043, -t * 0.037), -0.64, in.layer);
		let d = wave(pWave, dx, dy, scale * 0.07, vec2f(-t * 0.061, -t * 0.053), 1.82, in.layer);
		tilt = (a * 0.40 + b * 0.32 + c * 0.24 + d * 0.16 + swell.xy * 0.45) * waves;
		// Seen at a grazing angle, waves hide their own troughs and backs, so they look flatter. Left at full strength
		// they would scatter flecks of far scenery over the distance.
		tilt *= mix(0.25, 1.0, smoothstep(0.02, 0.35, abs(dot(viewDir, n))));
		out.height = swell.z;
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
// ambient occlusion), block light, and point lights.
fn diffuse_light(in: VoxelOut, n: vec3f, occlusion: f32) -> vec3f
{
	let hemisphere = mix(0.45, 1.0, n.y * 0.5 + 0.5);
	let sky = frame.ambient.rgb * hemisphere * occlusion * sky_light_factor(in.light.w);
	let block = in.light.rgb;
	let blockLight = block * block * frame.lighting.x * mix(0.5, 1.0, in.ambient);
	return sky + blockLight + point_lighting(in.relative, n);
}

// The sun's direct light reaching a point (its shadow, and none where the sky cannot be seen).
// Snapped to the 16x16 block-texture texel grid so every fragment in a texture pixel shares one shadow sample.
fn sun_reach(in: VoxelOut, n: vec3f) -> f32
{
	let facing = dot(n, frame.sunDirection.xyz);
	if (facing <= 0.0) { return 0.0; }
	let texelUv = (floor(in.uv * 16.0) + 0.5) / 16.0;
	let uvDelta = texelUv - in.uv;
	// Fade texel snapping out with distance so minified faces do not jump discontinuously across texels.
	let snapWeight = 1.0 - smoothstep(16.0, 48.0, length(in.relative));
	var snappedRelative = in.relative;
	if (snapWeight > 0.0)
	{
		let basis = tangent_basis(in.faceId, in.section);
		snappedRelative += (basis.tangent * uvDelta.x + basis.bitangent * uvDelta.y) * snapWeight;
	}
	return sun_visibility(snappedRelative, normalize(in.normal)) * smoothstep(0.05, 0.45, in.light.w);
}

@fragment
fn fs_voxel_opaque(in: VoxelOut) -> SceneSurface
{
	let s = surface_at(in, normalize(in.normal));
	// Cut-out faces (leaves) drop their clear texels; opaque textures are solid, so this never removes anything else.
	if (s.albedo.a < 0.5) { discard; }
	let material = materials[in.layer];
	let metalness = material.surface.x;
	let n = s.normal;
	let v = -normalize(in.relative);
	let nv = max(dot(n, v), 1e-4);
	let occlusion = 0.2 + 0.8 * in.ambient * in.ambient;
	let albedo = s.albedo.rgb;
	let diffuseColour = albedo * (1.0 - metalness);
	let f0 = mix(vec3f(material.surface.y), albedo, metalness);
	let roughness = clamp(s.roughness, 0.03, 1.0);

	let sun = frame.sunDirection.xyz;
	let reach = sun_reach(in, n);
	var colour = vec3f(0.0);
	if (reach > 0.0)
	{
		let nl = max(dot(n, sun), 0.0);
		colour += frame.sunColour.rgb * reach * (diffuseColour * nl * mix(0.55, 1.0, in.ambient) + ggx_specular(n, v, sun, roughness, f0));
	}
	colour += diffuseColour * diffuse_light(in, n, occlusion);
	// The sky reflected, fading out on rough surfaces (screen-space reflections replace it where they find something).
	let skyLight = sky_light_factor(in.light.w);
	let envFresnel = fresnel_schlick_rough(nv, f0, roughness);
	let gloss = (1.0 - roughness) * (1.0 - roughness);
	let reflectance = envFresnel * gloss * occlusion;
	colour += sky_colour(reflect(-v, n)) * skyLight * reflectance;
	colour += albedo * s.emission * material.surface.w;

	var out: SceneSurface;
	out.colour = vec4f(apply_fog(colour, in.relative), 1.0);
	out.surface = vec4f(encode_normal(n), roughness, luminance(reflectance));
	out.motion = vec4f(motion_vector(in.current, in.previous), in.light.w, 0.0);
	return out;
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
	var geometric = normalize(in.normal);
	let view = normalize(in.relative);
	// Seen from behind (from under water), the surface faces the other way. A body's far side only shows from inside it:
	// from outside, its near side accounts for all of it.
	let behind = dot(geometric, view) > 0.0;
	let volume = any(material.absorption.xyz > vec3f(0.0));
	if (behind && volume && frame.wrapped.w < 0.5) { discard; }
	if (behind) { geometric = -geometric; }
	var s = surface_at(in, geometric);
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
	let surfaceW = (frame.viewProjection * vec4f(in.relative, 1.0)).w;
	let distance = length(in.relative);
	let straight = scene_colour(uv);
	let behindW = scene_distance(uv);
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
	let refracted = select(straight, scene_colour(refractedUv), material.clear.y > 0.0);
	var bodyDepth = min(distance * max(refractedW / surfaceW - 1.0, 0.0), 64.0);
	if (behind) { bodyDepth = depth; }

	let sun = frame.sunDirection.xyz;
	let reach = sun_reach(in, n);
	let lightOnSurface = frame.ambient.rgb * skyLight + frame.sunColour.rgb * reach * max(dot(geometric, sun), 0.0)
		+ in.light.rgb * in.light.rgb * frame.lighting.x;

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
	let coverColour = s.albedo.rgb * (diffuse_light(in, geometric, 0.2 + 0.8 * in.ambient * in.ambient)
		+ frame.sunColour.rgb * reach * max(dot(n, sun), 0.0));
	body = mix(body, coverColour, cover);

	// Foam where the body is shallow, broken up by the waves and lapping with the wave height.
	let waveDepth = max(depth + (s.height - 0.5) * 0.14 * material.clear.z, 0.0);
	let foamAmount = material.absorption.w * (1.0 - smoothstep(0.0, 0.6, waveDepth)) * smoothstep(0.1, 0.5, s.tilt.x * 0.5 + 0.5 + (1.0 - smoothstep(0.0, 0.25, waveDepth)));
	body = mix(body, lightOnSurface * 0.85, clamp(foamAmount, 0.0, 1.0));

	// Reflection: the scene where a ray finds it on screen, else the sky (dimmed where the sky cannot be seen).
	let r = reflect(view, n);
	var reflection = sky_colour(r) * skyLight;
	if (frame.lighting.z > 0.5 && !behind)
	{
		// Water mirrors far islands too; other translucent surfaces (glass) only what is near.
		var hit: vec4f;
		if (volume) { hit = trace_reflection_far(in.relative + geometric * 0.05, r); }
		else { hit = trace_reflection(in.relative + geometric * 0.05, r); }
		reflection = mix(reflection, max(hit.rgb, vec3f(0.0)), hit.a);
	}
	let rawSpecular = ggx_specular(n, v, sun, roughness, vec3f(f0)) * frame.sunColour.rgb * reach * select(1.0, 0.5, behind);
	let specular = rawSpecular / (1.0 + rawSpecular * 0.85);
	let reflectAmount = select(fresnel, fresnel * 0.5, behind) * (1.0 - cover);

	var colour = reflection * reflectAmount + body * (1.0 - reflectAmount) + specular * (1.0 - cover);
	colour += s.albedo.rgb * s.emission * material.surface.w;
	// The shore: the surface fades into what is behind it where the body is very shallow.
	let edge = select(smoothstep(0.0, 0.12, waveDepth), 1.0, behind || !volume);
	colour = max(apply_fog(mix(straight, colour, edge), in.relative), vec3f(0.0));

	// The share of the scene behind that shows through unrefracted (blended with the target), and the rest written
	// out, so a target holding exactly the copied scene ends up as `colour`.
	let through = (1.0 - edge) + edge * (1.0 - reflectAmount) * (1.0 - cover) * clamp(luminance(transmittance), 0.0, 1.0)
		* fog_transmittance(in.relative);
	return vec4f(colour - straight * through, through);
}
