// Draws rigid voxel parts: a box each, with a trace through the part's own voxels inside it.

struct PartOut
{
	@builtin(position) position: vec4f,
	@location(0) local: vec3f,
	@location(1) viewZ: f32,
	@location(2) @interpolate(flat) origin: vec3f,
	@location(3) @interpolate(flat) part: u32,
};

@vertex
fn vs_part(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> PartOut
{
	let part = parts[instance];
	let face = vertex / 6u;
	let axis = face >> 1u;
	let side = f32(face & 1u);
	let corner = vertex % 6u;
	var uv = vec2f(f32(corner == 1u || corner == 2u || corner == 4u), f32(corner == 2u || corner == 4u || corner == 5u));
	if (side == 0.0) { uv = uv.yx; }
	var p: vec3f;
	if (axis == 0u) { p = vec3f(side, uv.x, uv.y); }
	else if (axis == 1u) { p = vec3f(uv.y, side, uv.x); }
	else { p = vec3f(uv.x, uv.y, side); }
	var out: PartOut;
	out.local = p * vec3f(model_size(part.info.x));
	let offset = part_point(part, out.local) - frame.camera.xyz;
	out.viewZ = dot(offset, frame.forward.xyz);
	let x = dot(offset, frame.right.xyz) / frame.right.w + frame.jitter.x * out.viewZ;
	let y = dot(offset, frame.up.xyz) / frame.up.w + frame.jitter.y * out.viewZ;
	out.position = vec4f(x, y, frame.camera.w, out.viewZ);
	out.origin = to_part_point(part, frame.camera.xyz);
	out.part = instance;
	return out;
}

struct PartPixel
{
	@location(0) key: vec2u,
	@builtin(frag_depth) depth: f32,
};

@fragment
fn fs_part(in: PartOut) -> PartPixel
{
	let model = parts[in.part].info.x;
	let size = vec3i(model_size(model));
	let occupied = models[model * 4u + 1u];
	// t is 1 at the box's side, and in proportion to the view distance.
	let d = safe_direction(in.local - in.origin);
	let inv = 1.0 / d;
	let positive = select(vec3i(0), vec3i(1), d > vec3f(0.0));
	let direction = positive * 2 - 1;
	let sides = (vec3f(select(size, vec3i(0), positive == vec3i(1))) - in.origin) * inv;
	var t = max(sides.x, max(sides.y, sides.z));
	var axis = select(select(2u, 0u, sides.x >= sides.z), 1u, sides.y >= sides.x && sides.y >= sides.z);
	var cell = clamp(vec3i(floor(in.origin + d * t)), vec3i(0), size - 1);
	var next = (vec3f(cell + positive) - in.origin) * inv;
	let stride = abs(inv);
	var found = false;
	var index = 0u;
	for (var i = 0; i < 192; i++)
	{
		index = u32(cell.x + size.x * (cell.z + size.z * cell.y));
		if ((models[occupied + (index >> 5u)] & (1u << (index & 31u))) != 0u) { found = true; break; }
		if (next.x <= next.y && next.x <= next.z) { axis = 0u; t = next.x; next.x += stride.x; cell.x += direction.x; }
		else if (next.y <= next.z) { axis = 1u; t = next.y; next.y += stride.y; cell.y += direction.y; }
		else { axis = 2u; t = next.z; next.z += stride.z; cell.z += direction.z; }
		if (any(cell < vec3i(0)) || any(cell >= size)) { break; }
	}
	if (!found) { discard; }
	let face = axis * 2u + select(0u, 1u, d[axis] <= 0.0);
	var out: PartPixel;
	out.key = vec2u(in.part | (parts[in.part].info.y << 24u), index | (face << 18u) | keyValid | keyPart);
	out.depth = frame.camera.w / (in.viewZ * t);
	return out;
}
