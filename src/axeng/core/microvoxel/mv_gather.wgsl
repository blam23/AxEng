// Takes the place of mv_steady.wgsl for a picture of something that stands still: the mean of every frame since it began, each
// drawn from another point in its pixels. Nothing is held back or blurred, so it goes on getting better.

@group(1) @binding(0) var<uniform> gathered: vec4f;	// x: frames before this one; y: how bright it is where it starts to be held back
@group(1) @binding(1) var colourIn: texture_2d<f32>;
@group(1) @binding(2) var sumIn: texture_2d<f32>;
@group(1) @binding(3) var sumOut: texture_storage_2d<rgba32float, write>;
@group(1) @binding(4) var historyOut: texture_storage_2d<rgba16float, write>;

// Averaged as they will roughly look, or the edge of something bright would stay jagged.
// Through a lens it is held back less: there something bright is to spread into a disc.
fn squash(c: vec3f) -> vec3f { return c / (1.0 + max(c.r, max(c.g, c.b)) / gathered.y); }
fn unsquash(c: vec3f) -> vec3f { return c / max(1.0 - max(c.r, max(c.g, c.b)) / gathered.y, 1e-4); }

@compute @workgroup_size(8, 8)
fn gather(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy)) { return; }
	var mean = squash(max(textureLoad(colourIn, id.xy, 0).rgb, vec3f(0.0)));
	if (gathered.x > 0.0) { mean = mix(textureLoad(sumIn, id.xy, 0).rgb, mean, 1.0 / (gathered.x + 1.0)); }
	textureStore(sumOut, id.xy, vec4f(mean, 1.0));
	textureStore(historyOut, id.xy, vec4f(unsquash(mean), 1.0));
}
