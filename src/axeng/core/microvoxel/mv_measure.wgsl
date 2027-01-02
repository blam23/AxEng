// How far away what is seen at one pixel is.

@group(1) @binding(0) var<uniform> asked: vec4f;	// xy: where, 0 to 1 from the top left
@group(1) @binding(1) var seenDistance: texture_2d<f32>;	// along the view
@group(1) @binding(2) var<storage, read_write> measured: f32;

@compute @workgroup_size(1)
fn measure()
{
	let size = vec2f(frame.size.xy);
	measured = textureLoad(seenDistance, vec2u(clamp(asked.xy * size, vec2f(0.0), size - 1.0)), 0).x;
}
