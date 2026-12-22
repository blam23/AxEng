// Reflections on opaque surfaces: for each pixel whose surface reflects (SceneSurface::surface.w), a ray is traced
// (reflect_scene in scene_inputs.wgsl); where it hits, the hit's colour replaces the sky the surface's own shader
// reflected. Added over the scene in HDR. Follows scene_common.wgsl and scene_inputs.wgsl.

@group(1) @binding(0) var surfaceTexture: texture_2d<f32>;
@group(1) @binding(1) var motionTexture: texture_2d<f32>;

struct ReflectOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
};

@vertex
fn vs_reflect(@builtin(vertex_index) index: u32) -> ReflectOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: ReflectOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	out.uv = vec2f(uv.x, 1.0 - uv.y);
	return out;
}

@fragment
fn fs_reflect(in: ReflectOut) -> @location(0) vec4f
{
	let texel = vec2i(in.position.xy);
	let surface = textureLoad(surfaceTexture, texel, 0);
	let weight = surface.w;
	let roughness = surface.z;
	let cutoff = frame.lighting.w;
	if (weight < 0.01 || roughness >= cutoff) { discard; return vec4f(0.0); }
	let uv = in.position.xy * frame.screen.zw;
	let position = scene_position(uv);
	let n = decode_normal(surface.xy);
	let view = normalize(position);
	if (dot(n, -view) <= 0.0) { discard; return vec4f(0.0); }
	var direction = reflect(view, n);
	if (frame.lighting.z > 3.5 && roughness > 0.12)
	{
		// The best quality scatters rays over a rough surface's lobe, a different way each frame (anti-aliasing averages them).
		let turn = 6.2831853 * fract(pixel_noise(in.position.xy) + 0.61803399 * (frame.time.z % 64.0));
		let out = sqrt(fract(pixel_noise(in.position.xy + vec2f(37.0, 17.0)) + 0.75487767 * (frame.time.z % 64.0)));
		let side = normalize(cross(direction, select(vec3f(0.0, 1.0, 0.0), vec3f(1.0, 0.0, 0.0), abs(direction.y) > 0.9)));
		let up = cross(side, direction);
		let scattered = normalize(direction + (side * cos(turn) + up * sin(turn)) * (out * roughness * roughness * 0.7));
		direction = select(direction, scattered, dot(scattered, n) > 0.02);
	}
	let cloudShare = cloud_share_before(position, 1.0);
	// Very smooth surfaces (far water, ice) reflect far scenery as well.
	let hit = reflect_scene(position + n * 0.02, n, direction, roughness < 0.12, cloudShare, weight);
	if (hit.a <= 0.0) { discard; return vec4f(0.0); }
	// What the surface's shader already reflected: the sky, dimmed by its sky light.
	let sky = sky_colour(direction) * sky_light_factor(textureLoad(motionTexture, texel, 0).z);
	let sharpness = 1.0 - smoothstep(cutoff * 0.5, cutoff, roughness);
	// (Only as much as shows through the clouds in front of the surface.)
	let amount = weight * hit.a * sharpness * fog_transmittance(position) * (1.0 - clouds_before(uv, cloudShare).a);
	return vec4f((hit.rgb - sky) * amount, 0.0);
}
