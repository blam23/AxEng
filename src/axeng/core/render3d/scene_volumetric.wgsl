// Light shafts: sunlight scattered by the air along each view ray, up to what the pixel shows, marched through the sun's
// shadow map so shadowed air stays dark. Added over the scene in HDR. Follows scene_common.wgsl.

@group(1) @binding(0) var sceneDepth: texture_depth_2d;

struct VolumeOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

@vertex
fn vs_volume(@builtin(vertex_index) index: u32) -> VolumeOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	let ndc = uv * 2.0 - 1.0;
	var out: VolumeOut;
	out.position = vec4f(ndc, 0.0, 1.0);
	out.ndc = ndc;
	return out;
}

// Henyey-Greenstein: most light scatters forwards, so shafts are strongest looking towards the sun.
fn phase(cosine: f32, g: f32) -> f32
{
	let g2 = g * g;
	return (1.0 - g2) / (4.0 * 3.14159265 * pow(1.0 + g2 - 2.0 * g * cosine, 1.5));
}

@fragment
fn fs_volume(in: VolumeOut) -> @location(0) vec4f
{
	if (frame.shadowSplits.w <= 0.0) { return vec4f(0.0); }
	// Drawn smaller than the scene: the depth of the scene pixel at this pixel's top left.
	let depth = textureLoad(sceneDepth, min(vec2i(vec2f(in.ndc.x * 0.5 + 0.5, 0.5 - in.ndc.y * 0.5) * vec2f(textureDimensions(sceneDepth))), vec2i(textureDimensions(sceneDepth)) - 1), 0);
	// Reverse depth: 0 is the sky. Far points use the shadow map's reach.
	let farPoint = frame.inverseViewProjection * vec4f(in.ndc, max(depth, 1e-7), 1.0);
	let end = farPoint.xyz / farPoint.w;
	let reach = frame.shadowSplits.z;
	let span = min(length(end), reach);
	let direction = normalize(end);
	let steps = 12;
	// A per-pixel offset (interleaved gradient noise) turns banding into fine grain.
	let noise = fract(52.9829189 * fract(dot(in.position.xy, vec2f(0.06711056, 0.00583715))));
	let stepLength = span / f32(steps);
	let strength = frame.shadowSplits.w;
	let blend = frame.shadowTexels.w;
	let cShadow = cloud_shadow(direction * (span * 0.5));
	var lit = 0.0;
	for (var i = 0; i < steps; i++)
	{
		let dist = (f32(i) + noise) * stepLength;
		let p = direction * dist;
		var cascade = 2u;
		if (dist < frame.shadowSplits.x) { cascade = 0u; }
		else if (dist < frame.shadowSplits.y) { cascade = 1u; }
		var vis = shadow_slot(p, cascade, 1u);
		if (blend < 1.0) { vis = mix(shadow_slot(p, cascade + 3u, 1u), vis, blend); }
		let fade = clamp((reach - dist) / (reach * 0.15), 0.0, 1.0);
		lit += mix(1.0, vis, strength * fade) * fog_transmittance(p);
	}
	lit *= stepLength * cShadow;
	let density = frame.fog.x * 5.0 * frame.fog.w;
	let scattering = phase(dot(direction, frame.sunDirection.xyz), 0.55) * density;
	return vec4f(frame.sunColour.rgb * lit * scattering, 0.0);
}
