struct View {
	viewport: vec4<f32>, // size xy, height scale
	camera: vec4<f32>, // position xy, zoom
	light: vec4<f32>, // towards the light (normalised), shading strength
};

@group(0) @binding(0) var<uniform> view : View;

// A MeshDraw, as MeshRenderer packs it.
struct Instance {
	tint: vec4<f32>,
	outline: vec4<f32>,
	params: vec4<f32>, // z, outline width, roughness
	parts: vec4<u32>, // first part, part count
};

@group(1) @binding(0) var<storage, read> instances : array<Instance>;
// Each draw's part transforms, already multiplied by its transform.
@group(1) @binding(1) var<storage, read> parts : array<mat4x4<f32>>;

const PI : f32 = 3.141592653589793;

struct VSIn {
	@location(0) position: vec3<f32>,
	@location(1) normal: vec3<f32>,
	@location(2) front: vec4<f32>,
	@location(3) back: vec4<f32>,
	@location(4) packed: u32,
};

struct VSOut {
	@builtin(position) pos: vec4<f32>,
	@location(0) normal: vec3<f32>,
	@location(1) front: vec4<f32>,
	@location(2) back: vec4<f32>,
	// One-hot by the vertex's corner, so each component is how near the fragment lies to that corner's opposite edge.
	@location(3) corner: vec3<f32>,
	@location(4) @interpolate(flat) edges: u32,
	@location(5) @interpolate(flat) instance: u32,
};

@vertex
fn vs_main(in_: VSIn, @builtin(instance_index) instanceIndex: u32) -> VSOut {
	let inst = instances[instanceIndex];
	let part = min(in_.packed & 0xFFFFu, inst.parts.y - 1u);
	let m = parts[inst.parts.x + part];
	let world = m * vec4<f32>(in_.position, 1.0);

	// Same transform and depth mapping as sprites and shapes, so they interleave by z.
	let screenPos = (world.xy - view.camera.xy) * view.camera.z + view.viewport.xy * 0.5;
	let ndcX = (screenPos.x / view.viewport.x) * 2.0 - 1.0;
	let ndcY = 1.0 - (screenPos.y / view.viewport.y) * 2.0;
	let z = inst.params.x + world.z * view.viewport.z;

	var out: VSOut;
	out.pos = vec4<f32>(ndcX, ndcY, 0.5 + atan(z) / PI, 1.0);
	// Parts are rigid (rotations, reflections, translations and uniform scale), so the matrix turns normals too.
	out.normal = (m * vec4<f32>(in_.normal, 0.0)).xyz;
	out.front = in_.front;
	out.back = in_.back;
	let corner = (in_.packed >> 16u) & 3u;
	out.corner = vec3<f32>(f32(corner == 0u), f32(corner == 1u), f32(corner == 2u));
	out.edges = (in_.packed >> 18u) & 7u;
	out.instance = instanceIndex;
	return out;
}

// The seen side's normal (facing the viewer) and whether it is the front.
struct Side {
	normal: vec3<f32>,
	front: bool,
};

fn seen_side(normal: vec3<f32>) -> Side {
	var side: Side;
	let n = normalize(normal);
	side.front = n.z >= 0.0;
	side.normal = select(-n, n, side.front);
	return side;
}

// How much of the outline covers the fragment: edge k (corner k to corner k + 1) is where the third corner's weight
// falls to zero.
fn outline_cover(corner: vec3<f32>, width3: vec3<f32>, edges: u32, outlineWidth: f32) -> f32 {
	var nearest = 1e9;
	for (var k = 0u; k < 3u; k++) {
		if ((edges & (1u << k)) != 0u) {
			let opposite = (k + 2u) % 3u;
			nearest = min(nearest, corner[opposite] / max(width3[opposite], 1e-6));
		}
	}
	return clamp(outlineWidth + 0.5 - nearest, 0.0, 1.0);
}

@fragment
fn fs_main(in_: VSOut) -> @location(0) vec4<f32> {
	// Derivatives first, while control flow is uniform.
	let width3 = fwidth(in_.corner);
	let inst = instances[in_.instance];
	let side = seen_side(in_.normal);
	var colour = select(in_.back, in_.front, side.front) * inst.tint;

	// Against a face turned to the viewer, which keeps its own colour.
	let towards = view.light.xyz;
	let lambert = max(dot(side.normal, towards), 0.0) / max(towards.z, 0.05);
	let shade = mix(1.0, min(lambert, 1.5), view.light.w);
	colour = vec4<f32>(colour.rgb * shade, colour.a);

	let cover = outline_cover(in_.corner, width3, in_.edges, inst.params.y) * inst.outline.a;
	colour = vec4<f32>(mix(colour.rgb, inst.outline.rgb, cover), colour.a);
	return colour;
}

struct SurfaceOut {
	@location(0) normal: vec4<f32>,
	@location(1) emissive: vec4<f32>,
};

// The lighting's surface pass (LightRenderer::SurfaceDraw): the seen side's normal (xy mapped to 0..1), roughness and
// that a surface is here; nothing glows.
@fragment
fn fs_surface(in_: VSOut) -> SurfaceOut {
	let inst = instances[in_.instance];
	let side = seen_side(in_.normal);
	var out: SurfaceOut;
	out.normal = vec4<f32>(side.normal.xy * 0.5 + vec2<f32>(0.5), inst.params.z, 1.0);
	out.emissive = vec4<f32>(0.0);
	return out;
}
