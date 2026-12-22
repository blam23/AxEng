// Smooth ground seen from afar (ax::HeightfieldRenderer): square tiles of heights, each drawn as one continuous surface with
// its normals and colours blended from vertex to vertex. Follows scene_common.wgsl.

struct Tile
{
	origin: vec3f,	// camera-relative
	spacing: f32,	// between vertices, in blocks
	// Dithered crossfade (HeightfieldRenderer::Fade): camera-relative rectangles {min x, max x, min z, max z}.
	fadeOut: vec4f,
	fadeIn: vec4f,
	slot: u32,	// which run of the vertices is this tile's
	outBand: f32,	// zero when off
	inBand: f32,
	pad: u32,
};

const tile_side = 65u;	// vertices along a side (HeightfieldRenderer::side)

// Two words a vertex (HeightfieldRenderer::pack): the height, with the normal's x and z; then the colours seen from above
// and from the side, 5:6:5 bits each and square-rooted.
@group(1) @binding(0) var<storage, read> heightVertices: array<vec2u>;
@group(1) @binding(1) var<storage, read> tiles: array<Tile>;

struct HeightOut
{
	@builtin(position) position: vec4f,
	@location(0) relative: vec3f,
	@location(1) normal: vec3f,
	// (Square roots, so what lies between a dark and a bright vertex looks half way, not nearly bright.)
	@location(2) top: vec3f,
	@location(3) side: vec3f,
	@location(4) current: vec4f,
	@location(5) previous: vec4f,
	@location(6) @interpolate(flat) tile: u32,
};

fn unpack_colour(bits: u32) -> vec3f
{
	return vec3f(f32(bits & 31u) / 31.0, f32((bits >> 5u) & 63u) / 63.0, f32((bits >> 11u) & 31u) / 31.0);
}

@vertex
fn vs_heightfield(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> HeightOut
{
	let tile = tiles[instance];
	let data = heightVertices[tile.slot * tile_side * tile_side + vertex];
	let place = vec3f(f32(vertex % tile_side) * tile.spacing, f32(data.x & 0xFFFFu) / 128.0, f32(vertex / tile_side) * tile.spacing);
	let slope = unpack4x8snorm(data.x).zw;
	var out: HeightOut;
	out.relative = tile.origin + place;
	out.normal = vec3f(slope.x, sqrt(max(1.0 - dot(slope, slope), 0.0)), slope.y);
	out.top = unpack_colour(data.y & 0xFFFFu);
	out.side = unpack_colour(data.y >> 16u);
	out.current = frame.unjitteredViewProjection * vec4f(out.relative, 1.0);
	out.previous = frame.previousViewProjection * vec4f(out.relative + frame.camera.xyz, 1.0);
	out.position = vec4f(out.current.xy - frame.jitter.xy * out.current.w, out.current.zw);
	out.tile = instance;
	return out;
}

fn height_bayer(pixel: vec2f) -> f32
{
	let m = array<f32, 16>(0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
	let p = vec2u(pixel) & vec2u(3u);
	return m[p.y * 4u + p.x] / 16.0;
}

fn height_rect_depth(r: vec4f, p: vec2f) -> f32
{
	return min(min(p.x - r.x, r.y - p.x), min(p.y - r.z, r.w - p.y));
}

fn height_hash(c: vec3i) -> f32
{
	var h = bitcast<u32>(c.x) * 747796405u + bitcast<u32>(c.y) * 2891336453u + bitcast<u32>(c.z) * 277803737u + 1u;
	h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
	h = (h >> 22u) ^ h;
	return f32(h) * (1.0 / 4294967296.0);
}

// Smooth noise (-1..1) in lumps `size` blocks across, fading out as they shrink towards a pixel. (Through space, not over
// the plan alone, or it would run down cliffs in streaks.)
fn height_noise(p: vec3f, size: f32, footprint: f32) -> f32
{
	let fade = smoothstep(1.0, 3.0, size / max(footprint, 1e-4));
	if (fade <= 0.0) { return 0.0; }
	let q = p / size;
	let i = vec3i(floor(q));
	let f = fract(q);
	let s = f * f * (3.0 - 2.0 * f);
	var layers: array<f32, 2>;
	for (var y = 0; y < 2; y++)
	{
		let c = i + vec3i(0, y, 0);
		layers[y] = mix(mix(height_hash(c), height_hash(c + vec3i(1, 0, 0)), s.x),
			mix(height_hash(c + vec3i(0, 0, 1)), height_hash(c + vec3i(1, 0, 1)), s.x), s.z);
	}
	return (mix(layers[0], layers[1], s.y) * 2.0 - 1.0) * fade;
}

@fragment
fn fs_heightfield(in: HeightOut) -> SceneSurface
{
	let footprint = max(length(dpdx(in.relative)), length(dpdy(in.relative)));
	let tile = tiles[in.tile];
	if (tile.outBand > 0.0 || tile.inBand > 0.0)
	{
		// The finer surface keeps a pixel where its share beats the pattern, the coarser one where it does not (as
		// fs_voxel_scaled, with which it may be crossfading).
		let pattern = height_bayer(in.position.xy) + 0.001;
		if (tile.outBand > 0.0 && clamp(height_rect_depth(tile.fadeOut, in.relative.xz) / tile.outBand, 0.0, 1.0) <= pattern) { discard; }
		if (tile.inBand > 0.0 && clamp(height_rect_depth(tile.fadeIn, in.relative.xz) / tile.inBand, 0.0, 1.0) > pattern) { discard; }
	}
	let n = normalize(in.normal);
	let view = normalize(in.relative);
	// The ground is really made of steps too small to see: of what faces the viewer, how much is their sides rather than
	// their tops grows with the slope, and with how far across it the view runs.
	let across = max(-dot(view.xz, n.xz), 0.0);
	let above = max(-view.y, 0.02) * max(n.y, 0.05);
	var albedo = mix(in.top * in.top, in.side * in.side, across / (across + above));
	// A little of the variety the real ground has, so wide slopes do not look like plastic: more of it on steep rock, in
	// lumps flatter than they are wide, as its ledges are.
	let place = in.relative + frame.wrapped.xyz;
	let rugged = 1.0 + 1.2 * smoothstep(0.75, 0.45, n.y);
	let ground = place * vec3f(1.0, mix(1.0, 2.5, smoothstep(0.75, 0.45, n.y)), 1.0);
	let variety = rugged * (height_noise(ground, 5.0, footprint) * 0.10 + height_noise(ground, 17.0, footprint) * 0.08
		+ height_noise(ground, 61.0, footprint) * 0.06);
	albedo = clamp(albedo * (1.0 + variety), vec3f(0.0), vec3f(1.0));
	if (precipitation_anywhere())
	{
		// Wet in the rain, white under falling snow (as weather_on_ground, by how much of the ground it would cover).
		let weather = precipitation_at(in.relative.xz);
		let up = smoothstep(0.5, 0.9, n.y);
		albedo *= 1.0 - 0.4 * weather.x * (1.0 - weather.y) * mix(0.55, 1.0, up);
		albedo = mix(albedo, vec3f(0.92, 0.94, 0.985), clamp(weather.x * weather.y * 1.35, 0.0, 1.0) * up);
	}

	let sun = frame.sunDirection.xyz;
	let nl = dot(n, sun);
	var colour = vec3f(0.0);
	if (nl > 0.0) { colour += frame.sunColour.rgb * sun_light(in.relative, n) * albedo * (nl * 0.95); }
	let occlusion = 0.85;
	colour += albedo * frame.ambient.rgb * (mix(0.45, 1.0, n.y * 0.5 + 0.5) * occlusion * sky_light_factor(1.0));

	var out: SceneSurface;
	out.colour = vec4f(apply_fog(colour, in.relative), 1.0);
	out.surface = vec4f(encode_normal(n), 0.95, 0.0);
	// (w: a coarse stand-in, as distant voxels are.)
	out.motion = vec4f(motion_vector(in.current, in.previous), 1.0, 1.0);
	return out;
}
