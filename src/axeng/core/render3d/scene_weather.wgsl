// 3D precipitation (rain streaks and drifting snowflakes) and jagged 3D lightning bolts, depth-tested against the
// opaque scene so terrain, roofs and structures occlude them naturally. Follows scene_common.wgsl.

// ---------- Precipitation (instanced world-anchored camera-facing billboards) ----------

struct PrecipOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
	@location(1) colour: vec4f,
	@location(2) @interpolate(flat) isSnow: f32,
};

fn hash_u32(n: u32) -> u32
{
	var x = n;
	x = (x ^ (x >> 16u)) * 0x45d9f3bu;
	x = (x ^ (x >> 16u)) * 0x45d9f3bu;
	return x ^ (x >> 16u);
}

fn rand01(seed: u32) -> f32
{
	return f32(hash_u32(seed) & 0xFFFFFFu) / 16777216.0;
}

@vertex
fn vs_precip(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> PrecipOut
{
	var out: PrecipOut;
	let intensity = frame.weather.x;
	let snowMix = frame.weather.y;
	let innerRadius = frame.weather.z;
	let lightning = frame.weather.w;

	// Quad corners (two triangles).
	const quadPos = array<vec2f, 6>(
		vec2f(-1.0, -1.0), vec2f(1.0, -1.0), vec2f(1.0, 1.0),
		vec2f(-1.0, -1.0), vec2f(1.0, 1.0), vec2f(-1.0, 1.0)
	);
	let corner = quadPos[vertex % 6u];
	out.uv = corner;

	// Split instances between a dense near volume (32^3), a wider far volume (64^3) and a distant one (128^3) whose
	// larger streaks and flakes thicken the weather into the distance. Every size divides 1024 (and so the 65536 wrap)
	// evenly so wrapping with frame.wrapped.xyz is completely seamless.
	let tier = instance & 7u;
	let isDistant = tier == 0u;
	let isFar = tier <= 3u;
	let boxSize = select(select(32.0, 64.0, isFar), 128.0, isDistant);
	let tierScale = select(select(1.0, 1.35, isFar), 2.2, isDistant);

	let h0 = rand01(instance * 3u + 11u);
	let h1 = rand01(instance * 3u + 29u);
	let h2 = rand01(instance * 3u + 47u);
	let hType = rand01(instance * 5u + 71u);
	let isSnow = select(0.0, 1.0, hType < snowMix);
	out.isSnow = isSnow;

	let t = frame.time.x;
	let wind = frame.wind.xy;

	// Fall speed and wind drift (chosen so 3600s wraps cleanly on every box; fixed, as a speed that changed with the
	// weather would move every drop by its change times the time). Storms (the heaviest precipitation) draw the rain
	// longer and thicker.
	let heavy = smoothstep(0.75, 1.0, intensity);
	let fallSpeed = select(24.0, 3.2, isSnow > 0.5);
	let windScale = select(3.5, 2.0, isSnow > 0.5);
	var drift = vec3f(wind.x * windScale * t, -fallSpeed * t, wind.y * windScale * t);
	if (isSnow > 0.5)
	{
		// Gentle horizontal flutter for snowflakes.
		let phase = h0 * 6.2831853 + t * (1.5 + h1 * 1.2);
		drift.x += sin(phase) * 0.85;
		drift.z += cos(phase * 0.83 + h2 * 6.2831853) * 0.85;
	}

	let seedPos = vec3f(h0, h1, h2) * boxSize;
	// World-anchored position wrapped into [-boxSize/2, +boxSize/2] around the camera.
	let rel = (fract((seedPos + drift - frame.wrapped.xyz) / boxSize) - 0.5) * boxSize;
	let dist = length(rel);

	// Fade near camera (and when sheltered under cover via innerRadius) and near the outer box edge.
	let nearStart = select(innerRadius, max(innerRadius, 14.0), isDistant);
	let nearFade = smoothstep(nearStart, nearStart + 2.5, dist);
	let farFade = 1.0 - smoothstep(boxSize * 0.4, boxSize * 0.49, dist);
	// Also keep precipitation below the cloud base.
	let cloudFade = 1.0 - smoothstep(frame.cloudParams.z - 8.0, frame.cloudParams.z + 8.0, rel.y);
	// Nothing falls under a roof (or a glass one, which the sky's light passes).
	let open = precipitation_open(rel).x;
	var fade = nearFade * farFade * cloudFade * open * min(intensity * 1.4, 1.0);
	// Only under cloud: none falls from a clear gap in the deck.
	if (fade > 0.005) { fade *= cloud_overhead(rel.xz); }

	if (fade <= 0.005)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		out.colour = vec4f(0.0);
		return out;
	}

	let viewDir = rel / max(dist, 1e-4);
	var right: vec3f;
	var up: vec3f;
	var halfWidth: f32;
	var halfHeight: f32;

	if (isSnow > 0.5)
	{
		// Camera-facing soft flake billboard.
		let worldUp = vec3f(0.0, 1.0, 0.0);
		right = normalize(cross(worldUp, viewDir));
		up = cross(viewDir, right);
		let size = mix(0.06, 0.11, h2) * tierScale;
		halfWidth = size;
		halfHeight = size;
	}
	else
	{
		// Rain streak aligned with its 3D fall + wind velocity, facing the camera around that axis.
		let vel = normalize(vec3f(wind.x * windScale, -fallSpeed, wind.y * windScale));
		up = -vel;
		let side = cross(viewDir, up);
		let sideLen = length(side);
		right = select(vec3f(1.0, 0.0, 0.0), side / sideLen, sideLen > 1e-4);
		halfWidth = 0.019 * tierScale * (1.0 + heavy * 0.3);
		halfHeight = mix(0.42, 0.75, h2) * tierScale * (1.0 + heavy * 0.5);
	}

	let worldVert = rel + right * (corner.x * halfWidth) + up * (corner.y * halfHeight);
	out.position = frame.viewProjection * vec4f(worldVert, 1.0);

	// Lit by sky, sun and lightning flash.
	let skyLight = frame.ambient.rgb * 1.4 + frame.skyHorizon.rgb * 0.35 + frame.sunColour.rgb * 0.18;
	let flash = vec3f(0.65, 0.78, 1.0) * lightning * 1.8;
	let baseRgb = select(vec3f(0.75, 0.82, 0.92), vec3f(0.95, 0.97, 1.0), isSnow > 0.5);
	let alpha = select(0.45 + heavy * 0.15, 0.85, isSnow > 0.5) * fade * select(select(1.0, 0.8, isFar), 0.6, isDistant);
	out.colour = vec4f(baseRgb * (skyLight + flash), alpha);
	return out;
}

@fragment
fn fs_precip(in: PrecipOut) -> @location(0) vec4f
{
	if (in.colour.a <= 0.001) { discard; }
	var mask: f32;
	if (in.isSnow > 0.5)
	{
		// Soft fluffy snowflake disc.
		let r2 = dot(in.uv, in.uv);
		if (r2 >= 1.0) { discard; }
		mask = (1.0 - r2) * (1.0 - r2);
	}
	else
	{
		// Tapered rain streak, bright along its centreline and soft at the ends.
		let ax = 1.0 - abs(in.uv.x);
		let ay = 1.0 - in.uv.y * in.uv.y;
		mask = max(ax * ax * ay, 0.0);
	}
	let a = in.colour.a * mask;
	if (a <= 0.001) { discard; }
	return vec4f(in.colour.rgb * a, a);
}

// ---------- Lightning bolt (procedural jagged branching 3D ribbon) ----------

struct LightningOut
{
	@builtin(position) position: vec4f,
	@location(0) edge: f32,	// -1..1 across the ribbon width
	@location(1) intensity: f32,
};

// Procedural 3D point along the main lightning trunk at fraction u in [0, 1] (0 top at cloud, 1 ground).
fn bolt_trunk_point(u: f32, top: vec3f, groundY: f32, seed: u32) -> vec3f
{
	let y = mix(top.y, groundY, u);
	let heightSpan = max(top.y - groundY, 20.0);
	let envelope = sin(u * pi);
	// Multi-frequency jagged lateral displacement (deterministic from seed).
	var offset = vec2f(0.0);
	var amp = heightSpan * 0.14;
	for (var oct = 0u; oct < 4u; oct++)
	{
		let freq = f32(2u << oct);
		let p = u * freq;
		let i0 = u32(floor(p));
		let f = fract(p);
		let s0 = seed + oct * 997u + i0 * 31u;
		let s1 = seed + oct * 997u + (i0 + 1u) * 31u;
		let v0 = vec2f(rand01(s0 * 2u + 1u) - 0.5, rand01(s0 * 2u + 2u) - 0.5) * 2.0;
		let v1 = vec2f(rand01(s1 * 2u + 1u) - 0.5, rand01(s1 * 2u + 2u) - 0.5) * 2.0;
		offset += mix(v0, v1, f) * amp;
		amp *= 0.48;
	}
	return vec3f(top.x + offset.x * envelope, y, top.z + offset.y * envelope);
}

// Procedural 3D point along branch `b` (0..2) at fraction v in [0, 1].
fn bolt_branch_point(b: u32, v: f32, top: vec3f, groundY: f32, seed: u32) -> vec3f
{
	let branchSeed = seed + (b + 1u) * 4099u;
	let startU = mix(0.18, 0.62, rand01(branchSeed + 3u));
	let startPt = bolt_trunk_point(startU, top, groundY, seed);
	let heightSpan = max(top.y - groundY, 20.0);
	let angle = rand01(branchSeed + 7u) * 6.2831853;
	let dir = vec3f(cos(angle) * 0.75, -0.65, sin(angle) * 0.75);
	let reach = heightSpan * mix(0.22, 0.42, rand01(branchSeed + 13u));
	var p = startPt + dir * (v * reach);
	// Jagged micro-kinks along the branch.
	let k0 = u32(floor(v * 6.0));
	let kf = fract(v * 6.0);
	let j0 = vec2f(rand01(branchSeed + k0 * 19u + 1u) - 0.5, rand01(branchSeed + k0 * 19u + 2u) - 0.5);
	let j1 = vec2f(rand01(branchSeed + (k0 + 1u) * 19u + 1u) - 0.5, rand01(branchSeed + (k0 + 1u) * 19u + 2u) - 0.5);
	let kink = mix(j0, j1, kf) * (heightSpan * 0.05 * sin(v * pi));
	p.x += kink.x;
	p.z += kink.y;
	return p;
}

@vertex
fn vs_lightning(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> LightningOut
{
	var out: LightningOut;
	let intensity = frame.weather.w;
	let seed = u32(frame.lightningExtra.x);
	if (intensity <= 0.001 || seed == 0u)
	{
		out.position = vec4f(0.0, 0.0, 2.0, 1.0);
		out.edge = 0.0;
		out.intensity = 0.0;
		return out;
	}

	const quadPos = array<vec2f, 6>(
		vec2f(-1.0, 0.0), vec2f(1.0, 0.0), vec2f(1.0, 1.0),
		vec2f(-1.0, 0.0), vec2f(1.0, 1.0), vec2f(-1.0, 1.0)
	);
	let corner = quadPos[vertex % 6u];
	let top = frame.lightningPos.xyz;
	let groundY = frame.lightningPos.w;

	// Instances 0..31: main trunk (32 segments). Instances 32..61: 3 branches of 10 segments each.
	var p0: vec3f;
	var p1: vec3f;
	var width: f32;
	var brightness: f32;
	if (instance < 32u)
	{
		let u0 = f32(instance) / 32.0;
		let u1 = f32(instance + 1u) / 32.0;
		p0 = bolt_trunk_point(u0, top, groundY, seed);
		p1 = bolt_trunk_point(u1, top, groundY, seed);
		width = mix(1.4, 0.75, u0);
		brightness = 1.0;
	}
	else
	{
		let sub = instance - 32u;
		let b = sub / 10u;
		let s = sub % 10u;
		let v0 = f32(s) / 10.0;
		let v1 = f32(s + 1u) / 10.0;
		p0 = bolt_branch_point(b, v0, top, groundY, seed);
		p1 = bolt_branch_point(b, v1, top, groundY, seed);
		width = mix(0.65, 0.15, v0);
		brightness = mix(0.65, 0.15, v0);
	}

	let p = mix(p0, p1, corner.y);
	let segDir = normalize(p1 - p0);
	let viewDir = normalize(p);
	var side = cross(viewDir, segDir);
	let sideLen = length(side);
	side = select(vec3f(1.0, 0.0, 0.0), side / sideLen, sideLen > 1e-4);

	// Slight angular minimum width so distant bolts stay crisp and visible.
	let dist = length(p);
	let finalWidth = max(width, dist * 0.0045);
	let worldVert = p + side * (corner.x * finalWidth);

	out.position = frame.viewProjection * vec4f(worldVert, 1.0);
	out.edge = corner.x;
	out.intensity = intensity * brightness;
	return out;
}

@fragment
fn fs_lightning(in: LightningOut) -> @location(0) vec4f
{
	if (in.intensity <= 0.001) { discard; }
	let d = abs(in.edge);
	// Blinding white-hot core with electric blue-violet halo (bloom spreads it further).
	let core = exp(-d * d * 18.0);
	let halo = exp(-d * d * 3.5) * 0.35;
	let colour = (vec3f(1.0, 0.98, 1.0) * core * 36.0 + vec3f(0.45, 0.65, 1.0) * halo * 12.0) * in.intensity;
	return vec4f(colour, 0.0);
}
