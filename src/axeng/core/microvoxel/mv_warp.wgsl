// Bends the picture where shocks pass and where hot air rises above glowing surfaces, after anti-aliasing so that
// nothing of it stays behind. A shock is a ball, and a ball is a circle in the picture from any side.

@group(1) @binding(0) var colourIn: texture_2d<f32>;
@group(1) @binding(1) var linearSampler: sampler;
@group(1) @binding(2) var colourOut: texture_storage_2d<rgba16float, write>;
@group(1) @binding(3) var seenKeys: texture_2d<u32>;

fn heat_at(pixel: vec2i, last: vec2i) -> f32
{
	let p = vec2u(clamp(pixel, vec2i(0), last));
	let key = textureLoad(seenKeys, p, 0).xy;
	if (key.y == 0u || (key.y & keyPart) != 0u || ((key.y >> 10u) & 255u) != 0u) { return 0.0; }
	let em = palette[volume_material(key_voxel(key))].emission.rgb;
	if (em.r <= 1.5 || em.r <= em.b * 2.5) { return 0.0; }
	return clamp((em.r - 1.5) * 0.35, 0.0, 1.0);
}

@compute @workgroup_size(8, 8)
fn warp(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let size = vec2f(frame.size.xy);
	let pixel = vec2f(id.xy) + 0.5;
	var offset = vec2f(0.0);
	var shine = 0.0;
	for (var i = 0u; i < u32(frame.weather.z); i++)
	{
		let ball = frame.shocks[i * 2u];
		let look = frame.shocks[i * 2u + 1u];
		// Pixels to a voxel at its middle.
		let scale = size.y / (2.0 * frame.up.w * max(dot(ball.xyz - frame.camera.xyz, frame.forward.xyz), 1.0));
		let away = pixel - look.zw;
		let far = max(length(away), 1.0);
		let band = (far / scale - ball.w) / look.x;
		if (abs(band) > 1.6) { continue; }
		// Squeezed ahead of the front and drawn out behind it.
		let front = exp(-band * band * 3.0) * look.y;
		offset -= away / far * front * look.x * scale * 0.2;
		shine += front;
	}
	var chroma = 0.06;
	let haze = frame.shadowTint.w;
	if (haze > 0.0)
	{
		let last = vec2i(frame.size.xy) - 1;
		let base = vec2i(id.xy);
		let step = max(1, i32(round(size.y / 140.0)));
		var heat = heat_at(base, last) * 0.45
			+ heat_at(base + vec2i(0, step), last) * 0.4
			+ heat_at(base + vec2i(0, step * 2), last) * 0.3
			+ heat_at(base + vec2i(0, step * 4), last) * 0.2;
		heat = min(heat, 1.0);
		if (heat > 0.01)
		{
			let time = frame.finish.z;
			let wave = vec2f(
				sin(pixel.y * 0.085 + time * 7.2 + pixel.x * 0.025),
				cos(pixel.x * 0.075 + time * 5.8 - pixel.y * 0.035));
			let amp = heat * haze * (size.y / 650.0) * 1.35;
			if (all(offset == vec2f(0.0))) { chroma = 0.015; }
			offset += wave * amp;
		}
	}
	if (all(offset == vec2f(0.0)))
	{
		textureStore(colourOut, id.xy, textureLoad(colourIn, id.xy, 0));
		return;
	}
	let low = 0.5 / size;
	let red = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset * (1.0 + chroma)) / size, low, 1.0 - low), 0.0).r;
	let green = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset) / size, low, 1.0 - low), 0.0).g;
	let blue = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset * (1.0 - chroma)) / size, low, 1.0 - low), 0.0).b;
	textureStore(colourOut, id.xy, vec4f(vec3f(red, green, blue) * (1.0 + shine * 0.14), 1.0));
}
