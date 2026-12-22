// The farthest depth under each part of the screen, from the depth pre-pass: a pyramid of textures, each texel the farthest
// (reverse depth: the least) of four in the level below. A box whose nearest point is farther than that wherever it could be
// seen is hidden (voxel_cull.wgsl). The first level is a fixed power of two in size, so the others halve exactly.

@group(0) @binding(0) var sceneDepth: texture_depth_2d;
@group(0) @binding(1) var farthestOut: texture_storage_2d<r32float, write>;
@group(0) @binding(2) var farthestIn: texture_2d<f32>;

@compute @workgroup_size(8, 8)
fn cs_farthest_base(@builtin(global_invocation_id) id: vec3u)
{
	let size = textureDimensions(farthestOut);
	if (any(id.xy >= size)) { return; }
	// Every pixel the texel covers any of.
	let full = vec2i(textureDimensions(sceneDepth));
	let scale = vec2f(full) / vec2f(size);
	let start = clamp(vec2i(floor(vec2f(id.xy) * scale)), vec2i(0), full - 1);
	let end = clamp(vec2i(ceil(vec2f(id.xy + 1u) * scale)), start + 1, full);
	var farthest = 1.0;
	for (var y = start.y; y < end.y; y++)
	{
		for (var x = start.x; x < end.x; x++) { farthest = min(farthest, textureLoad(sceneDepth, vec2i(x, y), 0)); }
	}
	textureStore(farthestOut, id.xy, vec4f(farthest, 0.0, 0.0, 0.0));
}

@compute @workgroup_size(8, 8)
fn cs_farthest_half(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= textureDimensions(farthestOut))) { return; }
	// (Once a side is down to one texel, only the other halves.)
	let last = textureDimensions(farthestIn) - 1u;
	let a = min(id.xy * 2u, last);
	let b = min(id.xy * 2u + 1u, last);
	let farthest = min(min(textureLoad(farthestIn, a, 0).r, textureLoad(farthestIn, vec2u(b.x, a.y), 0).r),
		min(textureLoad(farthestIn, vec2u(a.x, b.y), 0).r, textureLoad(farthestIn, b, 0).r));
	textureStore(farthestOut, id.xy, vec4f(farthest, 0.0, 0.0, 0.0));
}
