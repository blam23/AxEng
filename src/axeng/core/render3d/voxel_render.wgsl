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
@group(1) @binding(8) var<storage, read> batches: array<vec2u>;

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
	@location(8) tangent: vec3f,	// world directions of the texture's u and v
	@location(9) bitangent: vec3f,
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
	if (quad >= sections[entry.x].opaque) { return vec2u(no_section, 0u); }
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

	// Textures run along the world's vertical on side faces; the tangents follow the texture's u and v.
	var uv: vec2f;
	var tangent = vec3f(0.0);
	var bitangent = vec3f(0.0);
	if (axis == 1u)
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

	let relative = section.model * vec4f(local, 1.0);
	let previous = section.previousModel * vec4f(local, 1.0);
	var out: VoxelOut;
	out.relative = relative.xyz;
	out.normal = normalize((section.model * vec4f(normal, 0.0)).xyz);
	out.tangent = normalize((section.model * vec4f(tangent, 0.0)).xyz);
	out.bitangent = normalize((section.model * vec4f(bitangent, 0.0)).xyz);
	out.uv = uv;
	out.layer = layer;
	out.ambient = ao[cornerIndex] / 3.0;
	out.light = light;
	out.current = frame.unjitteredViewProjection * relative;
	out.previous = frame.previousViewProjection * previous;
	return out;
}

struct Surface
{
	albedo: vec4f,
	normal: vec3f,
	roughness: f32,
	emission: f32,	// the material texture's mask
	tilt: vec2f,	// the tangent-space normal's x and y (refraction offsets)
};

// One scale of scrolling waves: the material texture's normal at world position p over `scale` blocks.
fn wave(p: vec2f, dx: vec2f, dy: vec2f, scale: f32, drift: vec2f, layer: u32) -> vec2f
{
	return textureSampleGrad(materialTextures, smoothSampler, p / scale + drift, layer, dx / scale, dy / scale).rg * 2.0 - 1.0;
}

// The surface at a fragment: its colour, and its normal from the material texture (scrolled waves for animated
// materials) in the face's tangent frame.
fn surface_at(in: VoxelOut, n: vec3f) -> Surface
{
	let material = materials[in.layer];
	var out: Surface;
	out.albedo = textureSample(blockTextures, blockSampler, in.uv, in.layer);
	let detail = textureSample(materialTextures, blockSampler, in.uv, in.layer);
	out.roughness = detail.b;
	out.emission = detail.a;
	var tilt = (detail.rg * 2.0 - 1.0) * material.surface.z;
	// Where the world is, for waves (derivatives taken here, where every fragment of the quad runs).
	let world = in.relative + frame.wrapped.xyz;
	let p = select(vec2f(world.x + world.z, -world.y), world.xz, abs(n.y) >= 0.5);
	let dx = dpdx(p);
	let dy = dpdy(p);
	let waves = material.clear.z;
	if (waves > 0.0)
	{
		// Three scales of the texture's normals drifting across the world in different directions.
		let t = frame.time.x;
		let scale = material.clear.w;
		let a = wave(p, dx, dy, scale, vec2f(t * 0.021, t * 0.013), in.layer);
		let b = wave(p, dx, dy, scale * 0.41, vec2f(-t * 0.017, t * 0.029), in.layer);
		let c = wave(p, dx, dy, scale * 0.13, vec2f(t * 0.05, -t * 0.041), in.layer);
		tilt = (a * 0.55 + b * 0.35 + c * 0.25) * waves;
	}
	out.tilt = tilt;
	out.normal = normalize(n + in.tangent * tilt.x + in.bitangent * tilt.y);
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
fn sun_reach(in: VoxelOut, n: vec3f) -> f32
{
	let facing = dot(n, frame.sunDirection.xyz);
	if (facing <= 0.0) { return 0.0; }
	return sun_visibility(in.relative, normalize(in.normal)) * smoothstep(0.05, 0.45, in.light.w);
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

	// Refraction: the view behind pushed by the surface's tilt (more through deeper bodies), unless what is then seen is
	// in front of the surface.
	let bend = (n - geometric) * material.clear.y * clamp(depth, 0.25, 2.0);
	let bentClip = frame.viewProjection * vec4f(in.relative + bend, 1.0);
	var refractedUv = bentClip.xy / bentClip.w * vec2f(0.5, -0.5) + 0.5;
	refractedUv = clamp(refractedUv, vec2f(0.0), vec2f(1.0));
	var refractedW = scene_distance(refractedUv);
	if (refractedW < surfaceW)
	{
		refractedUv = uv;
		refractedW = behindW;
	}
	let refracted = scene_colour(refractedUv);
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

	// Foam where the body is shallow, broken up by the waves.
	let foamAmount = material.absorption.w * (1.0 - smoothstep(0.0, 0.6, depth)) * smoothstep(0.1, 0.5, s.tilt.x * 0.5 + 0.5 + (1.0 - smoothstep(0.0, 0.25, depth)));
	body = mix(body, lightOnSurface * 0.85, clamp(foamAmount, 0.0, 1.0));

	// Reflection: the scene where a ray finds it on screen, else the sky (dimmed where the sky cannot be seen).
	let r = reflect(view, n);
	var reflection = sky_colour(r) * skyLight;
	if (frame.lighting.z > 0.5 && !behind)
	{
		let hit = trace_reflection(in.relative + geometric * 0.05, r, pixel_noise(in.position.xy));
		reflection = mix(reflection, hit.rgb, hit.a);
	}
	let specular = ggx_specular(n, v, sun, roughness, vec3f(f0)) * frame.sunColour.rgb * reach;
	let reflectAmount = select(fresnel, fresnel * 0.5, behind) * (1.0 - cover);

	var colour = reflection * reflectAmount + body * (1.0 - reflectAmount) + specular * (1.0 - cover);
	colour += s.albedo.rgb * s.emission * material.surface.w;
	// The shore: the surface fades into what is behind it where the body is very shallow.
	let edge = select(smoothstep(0.0, 0.12, depth), 1.0, behind || !volume);
	colour = mix(straight, colour, edge);
	colour = apply_fog(colour, in.relative);

	// The share of the scene behind that shows through unrefracted (blended with the target), and the rest written
	// out, so a target holding exactly the copied scene ends up as `colour`.
	let through = (1.0 - edge) + edge * (1.0 - reflectAmount) * (1.0 - cover) * clamp(luminance(transmittance), 0.0, 1.0)
		* fog_transmittance(in.relative);
	return vec4f(colour - straight * through, through);
}
