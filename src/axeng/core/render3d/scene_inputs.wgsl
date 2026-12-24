// What translucent layers (and the reflection pass) can read of the opaque scene beneath them: its colour, copied after
// the opaque geometry, sky, clouds and reflections were drawn, its depth, and the clouds alone
// (SceneRenderer::scene_inputs_shader_source).
// Group 2 in translucent pipelines (SceneRenderer::scene_inputs_layout). Follows scene_common.wgsl.

@group(2) @binding(0) var sceneColour: texture_2d<f32>;
@group(2) @binding(1) var sceneDepth: texture_depth_2d;
@group(2) @binding(2) var sceneSampler: sampler;
// The clouds and rain veils as blended over the scene (premultiplied). Only drawn while the clouds are on.
@group(2) @binding(3) var sceneClouds: texture_2d<f32>;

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

// The clouds are blended over the opaque scene before anything translucent or reflected is drawn, so a surface seen
// through them (from above the deck) has to be put behind them again. This is how much of a pixel's cloud lies in front of
// a camera-relative point on its ray (0 none .. 1 all of it), where the opaque scene is `sceneRatio` times as far away.
fn cloud_share_before(relative: vec3f, sceneRatio: f32) -> f32
{
	if (frame.cloudParams.x <= 0.001) { return 0.0; }
	let distance = max(length(relative), 1e-4);
	let sceneDistance = distance * max(sceneRatio, 1.0);
	let rise = relative.y / distance;
	let slope = select(min(rise, -1e-4), max(rise, 1e-4), rise >= 0.0);
	let t0 = frame.cloudParams.z / slope;
	let t1 = (frame.cloudParams.z + frame.cloudParams.w) / slope;
	var enter = max(min(t0, t1), 0.0);
	var leave = min(max(t0, t1), sceneDistance);
	if (leave <= enter)
	{
		// The ray misses the deck: only rain veils, from near the camera (scene_clouds.wgsl) to the scene.
		enter = 20.0;
		leave = max(min(sceneDistance, 5200.0), enter + 1e-3);
	}
	// (All of it for a point at the scene itself, whatever the rounding.)
	return clamp((distance - enter) / max((leave - enter) * 0.9999, 1e-4), 0.0, 1.0);
}

// The nearest `share` of the clouds over a pixel (premultiplied).
fn clouds_before(uv: vec2f, share: f32) -> vec4f
{
	if (share <= 0.0) { return vec4f(0.0); }
	let clouds = textureSampleLevel(sceneClouds, sceneSampler, uv, 0.0);
	if (clouds.a <= 0.001) { return vec4f(0.0); }
	let alpha = 1.0 - pow(max(1.0 - clouds.a, 0.0), share);
	return vec4f(clouds.rgb * (alpha / clouds.a), alpha);
}

// The opaque scene's colour without the nearest `share` of the clouds over it: as seen from a surface behind those. Under
// thick cloud little of the scene is left to recover, but as little of the result shows through the cloud.
fn scene_colour_behind(uv: vec2f, share: f32) -> vec3f
{
	let clouds = clouds_before(uv, share);
	return max((scene_colour(uv) - clouds.rgb) / max(1.0 - clouds.a, 0.05), vec3f(0.0));
}

// Screen-space reflection: marches a camera-relative ray through the opaque scene's depth and returns the colour it hits
// (rgb) and how much to trust it (a: 0 for a miss, fading at the screen's edges and the ray's end). `cloudShare`: how much
// of the clouds lies between the camera and the reflecting surface (cloud_share_before), which the reflection leaves out.
// `limit`: something is known to stop the ray this far along, so nothing found beyond it counts (0 for no such thing).
fn trace_reflection_ex(origin: vec3f, direction: vec3f, maxLength: f32, maxSteps: i32, cloudShare: f32, limit: f32) -> vec4f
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
	let a = vec3f(startClip.xy / startClip.w * vec2f(0.5, -0.5) + 0.5, near / startClip.w);
	let b = vec3f(endClip.xy / endClip.w * vec2f(0.5, -0.5) + 0.5, near / endClip.w);
	// Enough steps to cross the screen in about 16-pixel strides, within limits (binary search refines hits to 0.5 px).
	let pixels = length(vec2f(b.xy - a.xy) * frame.screen.xy);
	let steps = clamp(i32(pixels / 16.0), 8, maxSteps);
	// Reverse-Z comparison directly in clip-depth space (p.z = near / w): ray is behind scene iff p.z < sceneDepth,
	// eliminating both divisions from every march and binary-search step.
	let depthSize = vec2f(textureDimensions(sceneDepth));
	let depthLimit = vec2i(depthSize) - 1;
	let invSteps = 1.0 / f32(steps);
	let stepP = (b - a) * invSteps;
	var pCur = a + stepP * 0.5;
	var previous = 0.0;
	var wasBehind = false;
	var hi = -1.0;
	for (var i = 1; i <= steps; i++)
	{
		if (any(pCur.xy < vec2f(0.0)) || any(pCur.xy > vec2f(1.0))) { break; }
		let t = (f32(i) - 0.5) * invSteps;
		let behind = pCur.z < textureLoad(sceneDepth, clamp(vec2i(pCur.xy * depthSize), vec2i(0), depthLimit), 0);
		if (behind && !wasBehind)
		{
			var lo = previous;
			var upper = t;
			for (var j = 0; j < 5; j++)
			{
				let mid = (lo + upper) * 0.5;
				let m = mix(a, b, mid);
				if (m.z < textureLoad(sceneDepth, clamp(vec2i(m.xy * depthSize), vec2i(0), depthLimit), 0)) { upper = mid; } else { lo = mid; }
			}
			let found = mix(a, b, upper);
			let hitDepth = textureLoad(sceneDepth, clamp(vec2i(found.xy * depthSize), vec2i(0), depthLimit), 0);
			let rayDistance = near / max(found.z, 1e-7);
			let hitDistance = near / max(hitDepth, 1e-7);
			if (rayDistance - hitDistance < 0.4 + rayDistance * 0.04)
			{
				hi = upper;
				break;
			}
		}
		wasBehind = behind;
		previous = t;
		pCur += stepP;
	}
	if (hi < 0.0) { return vec4f(0.0); }
	let p = mix(a, b, hi);
	// Fade towards the screen's edges and the end of the ray, where what lies beyond is unknown.
	let edge = min(min(p.x, 1.0 - p.x), min(p.y, 1.0 - p.y));
	var fade = clamp(edge * 12.0, 0.0, 1.0);
	if (limit <= 0.0) { fade *= 1.0 - smoothstep(0.75, 1.0, hi); }
	else if (length(scene_position(p.xy) - origin) > limit) { return vec4f(0.0); }
	// The sky reached through the scene is handled by the caller's fallback.
	if (textureLoad(sceneDepth, clamp(vec2i(p.xy * depthSize), vec2i(0), depthLimit), 0) <= 1e-6) { return vec4f(0.0); }
	return vec4f(scene_colour_behind(p.xy, cloudShare), fade);
}

// The usual reach: things within about a hundred blocks.
fn trace_reflection(origin: vec3f, direction: vec3f, cloudShare: f32) -> vec4f
{
	return trace_reflection_ex(origin, direction, 96.0, 48, cloudShare, 0.0);
}

// For smooth surfaces (water, ice), which show far scenery sharply: islands and hills out to the distant rings. The ray
// is marched in the same screen-space strides, so far things are found where they stand on screen; the thickness a hit may
// have grows with distance, so thin far silhouettes are found instead of flickering in and out.
fn trace_reflection_far(origin: vec3f, direction: vec3f, cloudShare: f32) -> vec4f
{
	return trace_reflection_ex(origin, direction, 2400.0, 36, cloudShare, 0.0);
}

// What a ray meets in the indirect light's volume of voxels round the camera (IndirectLight).
struct VoxelHit
{
	distance: f32,	// along the ray to the solid voxel it ends at; negative for none within reach
	normal: vec3f,	// of the face it meets there
	colour: vec3f,	// that voxel's
	glow: vec3f,	// the light that voxel gives off
	veil: vec3f,	// the light of the tinted voxels on the way (leaves, water, glass)
	through: vec3f,	// what they let past
};

// The light coming back from a voxel's face: the sun's (shadowed by everything the shadow maps hold, on the screen or not)
// and what the volume has gathered there, or the plain ambient light where it has not.
fn voxel_face_light(relative: vec3f, n: vec3f) -> vec3f
{
	let ambient = frame.ambient.rgb * mix(0.45, 1.0, n.y * 0.5 + 0.5);
	var light = indirect_light(relative, n, n, ambient, 1.0);
	let nl = dot(n, frame.sunDirection.xyz);
	if (nl > 0.0) { light += frame.sunColour.rgb * (nl * sun_visibility(relative + n * 0.03, n)); }
	return light;
}

fn trace_voxels(origin: vec3f, normal: vec3f, direction: vec3f, maxSteps: i32) -> VoxelHit
{
	var out: VoxelHit;
	out.distance = -1.0;
	out.veil = vec3f(0.0);
	out.through = vec3f(1.0);
	var start = origin + frame.indirectOffset.xyz;
	var cell = vec3i(floor(start));
	if (any(cell < vec3i(0)) || any(cell >= indirect_size)) { return out; }
	// From inside a voxel (a liquid's surface lies below its voxel's top; carved blocks' within them): from its face.
	if (textureLoad(indirectVoxels, indirect_wrap(frame.indirectOrigin.xyz + cell), 0).a > 0.25)
	{
		let axis = select(select(vec3f(0.0, 0.0, sign(normal.z)), vec3f(sign(normal.x), 0.0, 0.0), abs(normal.x) > abs(normal.z)),
			vec3f(0.0, sign(normal.y), 0.0), abs(normal.y) >= max(abs(normal.x), abs(normal.z)));
		start = select(start, select(vec3f(cell) - 0.001, vec3f(cell) + 1.001, axis > vec3f(0.0)), axis != vec3f(0.0));
		cell = vec3i(floor(start));
		if (any(cell < vec3i(0)) || any(cell >= indirect_size)) { return out; }
	}
	let forwards = direction > vec3f(0.0);
	let step = vec3i(select(vec3i(-1), vec3i(1), forwards));
	let inv = select(vec3f(1e9), 1.0 / abs(direction), abs(direction) > vec3f(1e-6));
	var next = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, forwards) * inv;
	// Bricks of 4 voxels a side with nothing in them (the volume's coarse level says) are crossed in one stride.
	var brick = cell >> vec3u(2u);
	var clear = indirect_brick_empty(frame.indirectOrigin.xyz + cell);
	for (var i = 0; i < maxSteps; i++)
	{
		var a = 0u;
		var t: f32;
		if (clear)
		{
			let least = brick * 4;
			let leave = select(start - vec3f(least), vec3f(least + vec3i(4)) - start, forwards) * inv;
			if (leave.y < leave[a]) { a = 1u; }
			if (leave.z < leave[a]) { a = 2u; }
			t = leave[a];
			cell = clamp(vec3i(floor(start + direction * t)), least, least + vec3i(3));
			cell[a] = select(least[a] - 1, least[a] + 4, forwards[a]);
			next = select(start - vec3f(cell), vec3f(cell + vec3i(1)) - start, forwards) * inv;
		}
		else
		{
			if (next.y < next[a]) { a = 1u; }
			if (next.z < next[a]) { a = 2u; }
			t = next[a];
			cell[a] += step[a];
			next[a] += inv[a];
		}
		if (any(cell < vec3i(0)) || any(cell >= indirect_size)) { return out; }
		let within = cell >> vec3u(2u);
		if (any(within != brick))
		{
			brick = within;
			clear = indirect_brick_empty(frame.indirectOrigin.xyz + cell);
			if (clear) { continue; }
		}
		let voxel = textureLoad(indirectVoxels, indirect_wrap(frame.indirectOrigin.xyz + cell), 0);
		// (No cover at all is something thin, a plant: it fills far less than its voxel, so the ray misses it. The screen
		// has its true shape.)
		if (voxel.a * 255.0 < 77.5) { continue; }
		var n = vec3f(0.0);
		n[a] = -f32(step[a]);
		if (voxel.a > 0.75)
		{
			out.distance = t;
			out.normal = n;
			out.colour = voxel.rgb;
			let level = (1.0 - voxel.a) * (255.0 / 50.0);
			out.glow = voxel.rgb / max(max(voxel.r, max(voxel.g, voxel.b)), 0.01) * (level * level * 64.0);
			return out;
		}
		// A tinted voxel covers part of what is behind it. (Its colour is what it lets through: less than that comes back.)
		let relative = start + direction * t - frame.indirectOffset.xyz;
		// (Less and less towards the end of the volume's reach: see reflect_scene.)
		let known = indirect_fade(relative);
		if (known <= 0.0) { continue; }
		let cover = clamp((voxel.a * 255.0 - 77.0) / 102.0, 0.0, 1.0) * known;
		if (cover > 0.02)
		{
			out.veil += out.through * (cover * voxel.rgb * voxel.rgb) * voxel_face_light(relative, n);
		}
		out.through *= (1.0 - cover) * mix(vec3f(1.0), voxel.rgb, known);
		if (max(out.through.r, max(out.through.g, out.through.b)) < 0.03)
		{
			out.distance = t;
			out.normal = n;
			out.colour = vec3f(0.0);
			out.glow = vec3f(0.0);
			return out;
		}
	}
	return out;
}

// A reflection by the quality set (SceneEnvironment::reflectionQuality), as trace_reflection returns it. `far`: a smooth
// surface that shows far scenery too. `share`: how much of what is seen the reflection makes up; too little to notice what
// is missing (water looked straight down on reflects a fiftieth), and only the screen is asked.
fn reflect_scene(origin: vec3f, normal: vec3f, direction: vec3f, far: bool, cloudShare: f32, share: f32) -> vec4f
{
	let quality = select(i32(frame.lighting.z) - 1, 0, share < 0.035);
	let traced = quality > 0 && frame.cloudShape.w > 0.5;
	var screen = vec4f(0.0);
	if (!traced || quality == 1)
	{
		if (far) { screen = trace_reflection_far(origin, direction, cloudShare); }
		else { screen = trace_reflection(origin, direction, cloudShare); }
		if (!traced || screen.a > 0.98) { return screen; }
	}
	var hit = trace_voxels(origin, normal, direction, select(select(320, 170, quality == 2), 64, quality == 1));
	// How much a solid voxel counts: less and less towards the distance from the camera the volume reaches on every side.
	// Beyond that it holds more on one side than another, and moves on by a chunk at a time: all of a hillside would come and
	// go at once.
	let solid = select(0.0, indirect_fade(origin + direction * hit.distance), hit.distance >= 0.0);
	if (solid <= 0.0) { hit.distance = -1.0; }
	if (quality > 1)
	{
		// What the screen shows has all its detail, and what the volume does not hold (whatever moves, plants, far off): used
		// as far as the voxels let the ray go.
		let reach = select(2400.0, 96.0, !far);
		if (hit.distance < 0.0) { screen = trace_reflection_ex(origin, direction, reach, 36, cloudShare, 0.0); }
		else { screen = trace_reflection_ex(origin, direction, hit.distance + 1.5, 32, cloudShare, hit.distance + 0.9); }
	}
	if (hit.distance < 0.0 && all(hit.through >= vec3f(0.999))) { return screen; }
	// The light of the voxels met, and how much they hide of what lies beyond them. That is the caller's to say (its sky has
	// the clouds in it), so what gets past them all is left out of the answer's trust.
	let sky = sky_colour(direction);
	var light = hit.veil;
	if (solid > 0.0)
	{
		let relative = origin + direction * hit.distance;
		let face = hit.colour * voxel_face_light(relative, hit.normal) + hit.glow;
		light += hit.through * mix(sky, face, exp(-frame.fog.x * hit.distance)) * solid;
	}
	let past = max(hit.through.r, max(hit.through.g, hit.through.b)) * (1.0 - solid);
	// (What gets past is tinted, if it is; the caller's is not, so what it has too much of comes off here, by this sky.)
	light = max(light - (vec3f(past) - hit.through * (1.0 - solid)) * sky, vec3f(0.0));
	let trust = screen.a + (1.0 - past) * (1.0 - screen.a);
	return vec4f((screen.rgb * screen.a + light * (1.0 - screen.a)) / max(trust, 1e-4), trust);
}
