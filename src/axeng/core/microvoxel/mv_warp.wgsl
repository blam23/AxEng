// Bends the picture where shocks pass, after anti-aliasing so that nothing of it stays behind. A shock is a ball, and a
// ball is a circle in the picture from any side.

@group(1) @binding(0) var colourIn: texture_2d<f32>;
@group(1) @binding(1) var linearSampler: sampler;
@group(1) @binding(2) var colourOut: texture_storage_2d<rgba16float, write>;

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
	if (all(offset == vec2f(0.0)))
	{
		textureStore(colourOut, id.xy, textureLoad(colourIn, id.xy, 0));
		return;
	}
	let low = 0.5 / size;
	let red = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset * 1.06) / size, low, 1.0 - low), 0.0).r;
	let green = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset) / size, low, 1.0 - low), 0.0).g;
	let blue = textureSampleLevel(colourIn, linearSampler, clamp((pixel + offset * 0.94) / size, low, 1.0 - low), 0.0).b;
	textureStore(colourOut, id.xy, vec4f(vec3f(red, green, blue) * (1.0 + shine * 0.14), 1.0));
}
