// Screen-space ambient occlusion over the whole opaque scene. For each pixel a few points are taken in the hemisphere
// above the surface and compared with the scene's depth; the share that lies behind nearer geometry darkens the pixel.
// Up close the radius is under a block, shading the creases of small detailed models and the corners between blocks;
// on coarse distant voxel cells (marked by the opaque pass in motion.w, whose baked per-vertex occlusion is mostly off)
// it grows with distance, so large cells do not look flat. Multiplied over the scene in HDR. Follows scene_common.wgsl and scene_inputs.wgsl; group 1
// is the reflection pass's layout (the surface and motion textures).

@group(1) @binding(0) var surfaceTexture: texture_2d<f32>;
@group(1) @binding(1) var motionTexture: texture_2d<f32>;

struct SsaoOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_ssao(@builtin(vertex_index) index: u32) -> SsaoOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: SsaoOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

fn interleaved_gradient_noise(pixel: vec2f) -> f32
{
	return fract(52.9829189 * fract(dot(pixel, vec2f(0.06711056, 0.00583715))));
}

const ssao_samples = 10;
const ssao_strength = 0.6;
// Up close: the radius in blocks, the strength, and how far out it reaches (fading over the second half).
const ssao_near_radius = 0.55;
const ssao_near_strength = 0.7;
const ssao_near_reach = 160.0;

@fragment
fn fs_ssao(in: SsaoOut) -> @location(0) vec4f
{
	let texel = vec2i(in.position.xy);
	// (The sky has no depth.)
	if (textureLoad(sceneDepth, texel, 0) <= 0.0) { discard; return vec4f(1.0); }
	let mask = textureLoad(motionTexture, texel, 0).w;
	let surface = textureLoad(surfaceTexture, texel, 0);
	let uv = in.position.xy * frame.screen.zw;
	let position = scene_position(uv);
	let distance = length(position);
	// Distant cells: beyond a few thousand blocks a pixel covers a whole hillside, and the occlusion would only shimmer.
	// Everything else: up close only, where creases a block or less across still span a few pixels.
	let reach = select((1.0 - smoothstep(ssao_near_reach * 0.5, ssao_near_reach, distance)) * ssao_near_strength,
		(1.0 - smoothstep(3000.0, 9000.0, distance)) * ssao_strength * mask, mask >= 0.02);
	if (reach <= 0.0) { discard; return vec4f(1.0); }
	let n = decode_normal(surface.xy);
	// On distant cells the radius grows with distance, so it stays a few pixels wide and a few cells deep.
	let radius = select(ssao_near_radius, 1.5 + distance * 0.02, mask >= 0.02);
	let up = select(vec3f(0.0, 1.0, 0.0), vec3f(1.0, 0.0, 0.0), abs(n.y) > 0.99);
	let tangent = normalize(cross(up, n));
	let bitangent = cross(n, tangent);
	// A different rotation every frame, so the temporal anti-aliasing averages the pattern away.
	let turn = interleaved_gradient_noise(in.position.xy + frame.time.z * 5.588238) * 6.2831853;
	var occlusion = 0.0;
	for (var i = 0; i < ssao_samples; i++)
	{
		let f = (f32(i) + 0.5) / f32(ssao_samples);
		let angle = f32(i) * 2.399963 + turn;
		let height = f;	// from flat to straight up
		let ring = sqrt(1.0 - height * height);
		let direction = tangent * (cos(angle) * ring) + bitangent * (sin(angle) * ring) + n * height;
		let scale = mix(0.25, 1.0, fract(f * 7.0 + 0.37));
		let point = position + direction * radius * scale;
		let screen = screen_of(point);
		if (screen.z <= 0.0 || any(screen.xy < vec2f(0.0)) || any(screen.xy > vec2f(1.0))) { continue; }
		let seen = scene_distance(screen.xy);
		// What stands in front of the sample point, within the radius, hides it (nearer things hide it fully).
		let gap = screen.z - seen;
		if (gap > radius * 0.04 + 0.05)
		{
			occlusion += smoothstep(0.0, 1.0, radius / max(gap, 1e-3)) ;
		}
	}
	occlusion = occlusion / f32(ssao_samples);
	let amount = occlusion * reach * fog_transmittance(position);
	let value = 1.0 - clamp(amount, 0.0, 0.85);
	return vec4f(value, value, value, 1.0);
}
