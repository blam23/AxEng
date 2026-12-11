// What translucent layers (and the reflection pass) can read of the opaque scene beneath them: its colour, copied after
// the opaque geometry, sky and reflections were drawn, and its depth (SceneRenderer::scene_inputs_shader_source).
// Group 2 in translucent pipelines (SceneRenderer::scene_inputs_layout). Follows scene_common.wgsl.

@group(2) @binding(0) var sceneColour: texture_2d<f32>;
@group(2) @binding(1) var sceneDepth: texture_depth_2d;
@group(2) @binding(2) var sceneSampler: sampler;

// A camera-relative point's place on the screen, in texture coordinates (and its clip w).
fn screen_of(relative: vec3f) -> vec3f
{
	let clip = frame.viewProjection * vec4f(relative, 1.0);
	return vec3f(clip.xy / clip.w * vec2f(0.5, -0.5) + 0.5, clip.w);
}

// The opaque scene's view distance (clip w) at a texel; very large for the sky.
fn scene_distance_at(texel: vec2i) -> f32
{
	let depth = textureLoad(sceneDepth, texel, 0);
	return frame.camera.w / max(depth, 1e-7);
}

fn scene_distance(uv: vec2f) -> f32
{
	let size = vec2f(textureDimensions(sceneDepth));
	let texel = clamp(vec2i(uv * size), vec2i(0), vec2i(size) - 1);
	return scene_distance_at(texel);
}

// The camera-relative position of the opaque scene at a pixel.
fn scene_position(uv: vec2f) -> vec3f
{
	let size = vec2f(textureDimensions(sceneDepth));
	let texel = clamp(vec2i(uv * size), vec2i(0), vec2i(size) - 1);
	let depth = max(textureLoad(sceneDepth, texel, 0), 1e-7);
	let ndc = vec2f(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
	let p = frame.inverseViewProjection * vec4f(ndc, depth, 1.0);
	return p.xyz / p.w;
}

fn scene_colour(uv: vec2f) -> vec3f
{
	return textureSampleLevel(sceneColour, sceneSampler, uv, 0.0).rgb;
}

// Screen-space reflection: marches a camera-relative ray through the opaque scene's depth and returns the colour it hits
// (rgb) and how much to trust it (a: 0 for a miss, fading at the screen's edges and the ray's end).
fn trace_reflection_ex(origin: vec3f, direction: vec3f, maxLength: f32, maxSteps: i32) -> vec4f
{
	let near = frame.camera.w;
	let startClip = frame.viewProjection * vec4f(origin, 1.0);
	var rayLength = maxLength;
	// Keep the ray in front of the camera.
	let endW = (frame.viewProjection * vec4f(origin + direction * rayLength, 1.0)).w;
	if (endW < near * 2.0)
	{
		rayLength = (startClip.w - near * 2.0) / max(startClip.w - endW, 1e-4) * rayLength;
	}
	if (rayLength <= 0.05) { return vec4f(0.0); }
	let endClip = frame.viewProjection * vec4f(origin + direction * rayLength, 1.0);
	let a = vec3f(startClip.xy / startClip.w * vec2f(0.5, -0.5) + 0.5, 1.0 / startClip.w);
	let b = vec3f(endClip.xy / endClip.w * vec2f(0.5, -0.5) + 0.5, 1.0 / endClip.w);
	// Enough steps to cross the screen in about 8-pixel strides, within limits.
	let pixels = length(vec2f(b.xy - a.xy) * frame.screen.xy);
	let steps = clamp(i32(pixels / 8.0), 8, maxSteps);
	// A hit is where the ray passes from in front of the scene to behind it, refined before its depth is judged, so it
	// does not depend on where the steps happen to fall (which would speckle grazing reflections). Passing behind
	// something nearer refines to its silhouette, deeper than the thickness, and the march carries on.
	var previous = 0.0;
	var wasBehind = false;
	var hi = -1.0;
	for (var i = 1; i <= steps; i++)
	{
		let t = (f32(i) - 0.5) / f32(steps);
		let p = mix(a, b, t);
		if (any(p.xy < vec2f(0.0)) || any(p.xy > vec2f(1.0))) { break; }
		let behind = 1.0 / p.z > scene_distance(p.xy);
		if (behind && !wasBehind)
		{
			var lo = previous;
			var upper = t;
			for (var j = 0; j < 6; j++)
			{
				let mid = (lo + upper) * 0.5;
				let m = mix(a, b, mid);
				if (1.0 / m.z > scene_distance(m.xy)) { upper = mid; } else { lo = mid; }
			}
			let found = mix(a, b, upper);
			let rayDistance = 1.0 / found.z;
			if (rayDistance - scene_distance(found.xy) < 0.4 + rayDistance * 0.04)
			{
				hi = upper;
				break;
			}
		}
		wasBehind = behind;
		previous = t;
	}
	if (hi < 0.0) { return vec4f(0.0); }
	let p = mix(a, b, hi);
	// Fade towards the screen's edges and the end of the ray, where what lies beyond is unknown.
	let edge = min(min(p.x, 1.0 - p.x), min(p.y, 1.0 - p.y));
	let fade = clamp(edge * 12.0, 0.0, 1.0) * (1.0 - smoothstep(0.75, 1.0, hi));
	// The sky reached through the scene is handled by the caller's fallback.
	if (scene_distance(p.xy) > 1e6) { return vec4f(0.0); }
	return vec4f(scene_colour(p.xy), fade);
}

// The usual reach: things within about a hundred blocks.
fn trace_reflection(origin: vec3f, direction: vec3f) -> vec4f
{
	return trace_reflection_ex(origin, direction, 96.0, 48);
}

// For smooth surfaces (water, ice), which show far scenery sharply: islands and hills out to the distant rings. The ray
// is marched in the same screen-space strides, so far things are found where they stand on screen; the thickness a hit may
// have grows with distance, so thin far silhouettes are found instead of flickering in and out.
fn trace_reflection_far(origin: vec3f, direction: vec3f) -> vec4f
{
	return trace_reflection_ex(origin, direction, 2400.0, 96);
}
