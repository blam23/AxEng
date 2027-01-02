// Takes the place of mv_steady.wgsl for a picture of something that stands still: the mean of every frame since it began, each
// drawn from another point in its pixels. Nothing is held back or blurred, so it goes on getting better.

@group(1) @binding(0) var<uniform> gathered: vec4u;	// x: frames before this one
@group(1) @binding(1) var colourIn: texture_2d<f32>;
@group(1) @binding(2) var sumIn: texture_2d<f32>;
@group(1) @binding(3) var sumOut: texture_storage_2d<rgba32float, write>;
@group(1) @binding(4) var historyOut: texture_storage_2d<rgba16float, write>;

// Averaged as they will roughly look, or the edge of something bright would stay jagged.
fn squash(c: vec3f) -> vec3f { return c / (1.0 + max(c.r, max(c.g, c.b))); }
fn unsquash(c: vec3f) -> vec3f { return c / max(1.0 - max(c.r, max(c.g, c.b)), 1e-4); }

@compute @workgroup_size(8, 8)
fn gather(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	var mean = squash(max(textureLoad(colourIn, id.xy, 0).rgb, vec3f(0.0)));
	if (gathered.x > 0u) { mean = mix(textureLoad(sumIn, id.xy, 0).rgb, mean, 1.0 / f32(gathered.x + 1u)); }
	textureStore(sumOut, id.xy, vec4f(mean, 1.0));
	textureStore(historyOut, id.xy, vec4f(unsquash(mean), 1.0));
}
