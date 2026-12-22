// The clouds' shadow map: how dense the cloud deck is over each cell of a grid in the clouds' own space (with the
// local weather's density, darkness and height), so a pass that shades a surface (and the light shafts) looks it up
// instead of evaluating the clouds' noise for every pixel. Follows scene_common.wgsl (see cloud_shadow there, which reads it).

struct CloudShadowOut
{
	@builtin(position) position: vec4f,
};

@vertex
fn vs_cloud_shadow(@builtin(vertex_index) index: u32) -> CloudShadowOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	var out: CloudShadowOut;
	out.position = vec4f(uv * 2.0 - 1.0, 0.0, 1.0);
	return out;
}

@fragment
fn fs_cloud_shadow(in: CloudShadowOut) -> @location(0) vec4f
{
	let noise = cloud_shadow_origin() + (in.position.xy - cloud_shadow_texels * 0.5) * cloud_shadow_cell;
	// The local weather comes along, so what reads the map need not look it up again.
	let weather = cloud_weather(noise - frame.cloudStyle.zw);
	let base = cloud_base_density(noise, weather.x);
	return vec4f(base * weather.y, weather.y, weather.z, cloud_top(noise, base, weather));
}
