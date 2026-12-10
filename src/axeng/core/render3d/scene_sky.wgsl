// The sky: a full screen triangle at the far plane (reverse depth 0), drawn after opaque geometry so only uncovered
// pixels pay for it.

struct SkyOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

@vertex
fn vs_sky(@builtin(vertex_index) index: u32) -> SkyOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	let ndc = uv * 2.0 - 1.0;
	var out: SkyOut;
	out.position = vec4f(ndc, 0.0, 1.0);
	out.ndc = ndc;
	return out;
}

@fragment
fn fs_sky(in: SkyOut) -> @location(0) vec4f
{
	// A point on the far side of the view; the camera sits at the origin.
	let far = frame.inverseViewProjection * vec4f(in.ndc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	var colour = sky_colour(direction);
	// The sun's disc.
	let towardsSun = dot(direction, frame.sunDirection.xyz);
	let disc = smoothstep(frame.sunDirection.w, frame.sunDirection.w + 0.0002, towardsSun);
	colour += frame.sunColour.rgb * disc * 40.0;
	return vec4f(colour, 1.0);
}
