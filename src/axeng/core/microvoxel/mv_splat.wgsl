// Marks the cells of a coarse grid round the view that parts fill, so any number of them blocks and bounces light at a
// fixed cost.

@group(1) @binding(0) var<storage, read_write> movers: array<atomic<u32>>;

const moverCells = vec3i(320, 64, 320);
const moverMacros = vec3i(40, 8, 40);
const moverBits = 12800u;	// after a word for each 8x8x8 macro cell
const moverColours = 217600u;	// after a bit for each cell

@compute @workgroup_size(64)
fn splat(@builtin(workgroup_id) group: vec3u, @builtin(local_invocation_index) lane: u32)
{
	if (group.x >= frame.size.w) { return; }
	let part = parts[group.x];
	if ((part.info.w & 1u) == 0u) { return; }
	let size = model_size(part.info.x);
	// Most parts there are lie nowhere near the grid.
	let scale = sqrt(part_scale2(part));
	let middle = part_point(part, vec3f(size) * 0.5) - vec3f(frame.movers.xyz);
	let reach = length(vec3f(size) * scale) * 0.5;
	if (any(middle < vec3f(-reach)) || any(middle > vec3f(moverCells * frame.movers.w) + reach)) { return; }
	// A model finer than the volume needs no more looks at it than its size is worth.
	// A great one is thick enough to be looked at more coarsely, as long as no cell is passed over: it is walked by one group alone.
	let great = max(size.x, max(size.y, size.z)) >= 32u;
	let step = u32(max(1.0, floor(f32(frame.movers.w) * select(0.5, 0.95, great) / max(scale.x, max(scale.y, scale.z)))));
	let counts = (size + step - 1u) / step;
	let total = counts.x * counts.y * counts.z;
	for (var i = lane; i < total; i += 64u)
	{
		let v = vec3u(i % counts.x, i / (counts.x * counts.z), i / counts.x % counts.z) * step;
		let index = v.x + size.x * (v.z + size.z * v.y);
		if (!model_solid(part.info.x, index)) { continue; }
		let p = part_point(part, vec3f(v) + 0.5 * f32(step));
		let offset = vec3i(floor(p)) - frame.movers.xyz;
		let cell = offset / frame.movers.w;
		if (any(offset < vec3i(0)) || any(cell >= moverCells)) { continue; }
		let c = u32(cell.x + moverCells.x * (cell.z + moverCells.z * cell.y));
		let bit = 1u << (c & 31u);
		if ((atomicOr(&movers[moverBits + (c >> 5u)], bit) & bit) != 0u) { continue; }
		let m = cell / 8;
		let oct = u32(((cell.x >> 2) & 1) | (((cell.z >> 2) & 1) << 1) | (((cell.y >> 2) & 1) << 2));
		atomicOr(&movers[u32(m.x + moverMacros.x * (m.z + moverMacros.z * m.y))], 1u << oct);
		let colour = palette[model_material(part.info.x, index)].colour.rgb * unpack4x8unorm(part.info.z).rgb;
		atomicStore(&movers[moverColours + c], pack4x8unorm(vec4f(colour, 1.0)));
	}
}
