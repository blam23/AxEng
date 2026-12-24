// Temporal anti-aliasing. A point's place last frame needs only the camera's step (views do not turn between frames) and,
// on a part, the part's last transform.

@group(1) @binding(0) var<storage, read> previousParts: array<Part>;
@group(1) @binding(1) var seenKeys: texture_2d<u32>;
@group(1) @binding(2) var seenDistance: texture_2d<f32>;
@group(1) @binding(3) var colourIn: texture_2d<f32>;
@group(1) @binding(4) var historyIn: texture_2d<f32>;
@group(1) @binding(5) var linearSampler: sampler;
@group(1) @binding(6) var historyOut: texture_storage_2d<rgba16float, write>;

fn squash(c: vec3f) -> vec3f { return c / (1.0 + max(c.r, max(c.g, c.b))); }
fn unsquash(c: vec3f) -> vec3f { return c / max(1.0 - max(c.r, max(c.g, c.b)), 1e-4); }

@compute @workgroup_size(8, 8)
fn steady(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	let last = vec2i(frame.size.xy) - 1;
	let now = squash(textureLoad(colourIn, id.xy, 0).rgb);
	var low = now;
	var high = now;
	var sum = now;
	var squares = now * now;
	var nearest = textureLoad(seenDistance, id.xy, 0).x;
	var nearestPixel = vec2i(id.xy);
	for (var i = 0; i < 9; i++)
	{
		if (i == 4) { continue; }
		let pixel = clamp(vec2i(id.xy) + vec2i(i % 3 - 1, i / 3 - 1), vec2i(0), last);
		let c = squash(textureLoad(colourIn, pixel, 0).rgb);
		low = min(low, c);
		high = max(high, c);
		sum += c;
		squares += c * c;
		let t = textureLoad(seenDistance, pixel, 0).x;
		if (t < nearest) { nearest = t; nearestPixel = pixel; }
	}
	let mean = sum / 9.0;
	let deviation = sqrt(max(squares / 9.0 - mean * mean, vec3f(0.0))) * 1.25;
	low = max(low, mean - deviation);
	high = min(high, mean + deviation);

	let size = vec2f(frame.size.xy);
	let at = (vec2f(nearestPixel) + 0.5) / size;
	let ndc = vec2f(at.x * 2.0 - 1.0, 1.0 - at.y * 2.0) - frame.jitter.xy;
	let here = (frame.forward.xyz + frame.right.xyz * (ndc.x * frame.right.w) + frame.up.xyz * (ndc.y * frame.up.w)) * nearest;
	var p = frame.camera.xyz + here;
	let key = textureLoad(seenKeys, nearestPixel, 0).xy;
	if ((key.y & keyPart) != 0u)
	{
		let index = key.x & 0xffffffu;
		if (previousParts[index].info.y == parts[index].info.y) { p = part_point(previousParts[index], to_part_point(parts[index], p)); }
	}
	let before = p - frame.previousCamera.xyz;
	let beforeNdc = vec2f(dot(before, frame.right.xyz) / frame.previousTangents.x, dot(before, frame.up.xyz) / frame.previousTangents.y)
		/ dot(before, frame.forward.xyz);
	let motion = (ndc - beforeNdc) * vec2f(0.5, -0.5);
	let uv = (vec2f(id.xy) + 0.5) / size - motion;
	var out = now;
	if (all(uv > vec2f(0.0)) && all(uv < vec2f(1.0)) && frame.previousTangents.z > 0.0)
	{
		let old = squash(textureSampleLevel(historyIn, linearSampler, uv, 0.0).rgb);
		out = mix(clamp(old, low, high), now, clamp(0.08 + length(motion * size) * 0.01, 0.08, 0.2));
	}
	textureStore(historyOut, id.xy, vec4f(unsquash(out), 1.0));
}
