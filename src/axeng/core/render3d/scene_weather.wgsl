// 3D precipitation (rain streaks and drifting snowflakes) and jagged 3D lightning bolts, depth-tested against the
// opaque scene so terrain, roofs and structures occlude them naturally. Follows scene_common.wgsl.

// ---------- Precipitation (instanced world-anchored camera-facing billboards) ----------

struct PrecipOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
	@location(1) colour: vec4f,
	@location(2) @interpolate(flat) isSnow: f32,
	// Snowflakes: x the flake's radius in pixels, y its shape seed (0..1).
	@location(3) @interpolate(flat) flake: vec2f,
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
	let innerRadius = frame.weather.z;
	let lightning = frame.weather.w;

	// Quad corners (two triangles).
	const quadPos = array<vec2f, 6>(
		vec2f(-1.0, -1.0), vec2f(1.0, -1.0), vec2f(1.0, 1.0),
		vec2f(-1.0, -1.0), vec2f(1.0, 1.0), vec2f(-1.0, 1.0)
	);
	let corner = quadPos[vertex % 6u];
	out.uv = corner;

	// Split instances between a dense near volume (32^3, six in sixteen of them), a wider far volume (64^3, five) and a
	// distant one (256^3, out to about 120 blocks, five) whose larger streaks and flakes thicken the weather into the
	// distance, and show rain or snow a little way off before the camera is in it. Every size divides 1024 (and so the
	// 65536 wrap) evenly so wrapping with frame.wrapped.xyz is completely seamless.
	let tier = instance & 15u;
	let isDistant = tier <= 4u;
	let isFar = tier <= 9u;
	let boxSize = select(select(32.0, 64.0, isFar), 256.0, isDistant);
	let tierScale = select(select(1.0, 1.35, isFar), 3.0, isDistant);

	let h0 = rand01(instance * 3u + 11u);
	let h1 = rand01(instance * 3u + 29u);
	let h2 = rand01(instance * 3u + 47u);
	let hType = rand01(instance * 5u + 71u);
	let hKeep = rand01(instance * 7u + 83u);

	let t = frame.time.x;
	let wind = frame.wind.xy;

	// Where a particle is, from rain to snow: each flake or drop is one or the other by the weather where it would be
	// with the slower snow's drift (so it does not change as it falls), and then falls as that.
	let snowDrift = vec3f(wind.x * 2.0 * t, -3.2 * t, wind.y * 2.0 * t);
	let seedPos = vec3f(h0, h1, h2) * boxSize;
	let snowRel = (fract((seedPos + snowDrift - frame.wrapped.xyz) / boxSize) - 0.5) * boxSize;
	let isSnow = select(0.0, 1.0, hType < precipitation_at(snowRel.xz).y);
	out.isSnow = isSnow;

	// Fall speed and wind drift (chosen so 3600s wraps cleanly on every box; fixed, as a speed that changed with the
	// weather would move every drop by its change times the time).
	let fallSpeed = select(25.6, 3.2, isSnow > 0.5);
	let windScale = select(3.5, 2.0, isSnow > 0.5);
	var drift = vec3f(wind.x * windScale * t, -fallSpeed * t, wind.y * windScale * t);
	if (isSnow > 0.5)
	{
		// Gentle horizontal flutter for snowflakes.
		let phase = h0 * 6.2831853 + t * (1.5 + h1 * 1.2);
		drift.x += sin(phase) * 0.85;
		drift.z += cos(phase * 0.83 + h2 * 6.2831853) * 0.85;
	}

	// World-anchored position wrapped into [-boxSize/2, +boxSize/2] around the camera.
	let rel = (fract((seedPos + drift - frame.wrapped.xyz) / boxSize) - 0.5) * boxSize;
	let dist = length(rel);
	// How heavy it is where the particle is: as many are drawn as the heaviest round the camera needs, and where it is
	// lighter (or none falls, at the edge of a front) the share of them that the weather there would have are kept. So
	// rain or snow a little way off shows ahead of walking into it. Storms (the heaviest) draw the rain longer and thicker.
	let intensity = precipitation_at(rel.xz).x;
	let heavy = smoothstep(0.75, 1.0, intensity);
	let kept = select(0.0, 1.0, hKeep * max(frame.weather.x, 1e-3) < intensity);

	// Fade near camera (and when sheltered under cover via innerRadius) and near the outer box edge.
	let nearStart = select(innerRadius, max(innerRadius, 14.0), isDistant);
	let nearFade = smoothstep(nearStart, nearStart + 2.5, dist);
	let farFade = 1.0 - smoothstep(boxSize * 0.4, boxSize * 0.49, dist);
	// Also keep precipitation below the cloud base.
	let cloudFade = 1.0 - smoothstep(frame.cloudParams.z - 8.0, frame.cloudParams.z + 8.0, rel.y);
	// Nothing falls under a roof (or a glass one, which the sky's light passes).
	let open = precipitation_open(rel).x;
	var fade = nearFade * farFade * cloudFade * open * kept * min(intensity * 1.4, 1.0);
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

	// At least most of a pixel across, so distant streaks and flakes still show (fainter, for the same light): the
	// projection's vertical scale is the length of its y row (the view's rotation keeps lengths).
	let vp = frame.viewProjection;
	let yScale = length(vec3f(vp[0][1], vp[1][1], vp[2][1]));
	let pixel = 2.0 * dist / max(yScale * frame.screen.y, 1e-4);
	let thinnest = pixel * 0.7;
	var thinned = 1.0;
	if (halfWidth < thinnest)
	{
		thinned = halfWidth / thinnest;
		halfHeight *= select(1.0, thinnest / halfWidth, isSnow > 0.5);
		halfWidth = thinnest;
	}
	let worldVert = rel + right * (corner.x * halfWidth) + up * (corner.y * halfHeight);
	out.position = frame.viewProjection * vec4f(worldVert, 1.0);
	var glint = 1.0;
	if (isSnow > 0.5)
	{
		// Each flake spins in the view and tumbles (foreshortened along one of its axes as it turns edge-on), and the
		// odd one catches the light as it turns.
		let spin = h0 * 6.2831853 + t * (0.4 + h1 * 0.9) * select(-1.0, 1.0, h2 < 0.5);
		let tumble = mix(0.45, 1.0, abs(cos(t * (0.6 + h2 * 0.9) + h1 * 6.2831853)));
		let c = cos(spin);
		let s = sin(spin);
		out.uv = vec2f(c * corner.x + s * corner.y, (c * corner.y - s * corner.x) / tumble);
		out.flake = vec2f(halfWidth / max(pixel, 1e-5), rand01(instance * 11u + 5u));
		glint = 1.0 + 0.6 * pow(max(cos(spin * 3.0 + h2 * 6.2831853), 0.0), 24.0);
	}

	// Lit by sky, sun and lightning flash.
	let skyLight = frame.ambient.rgb * 1.4 + frame.skyHorizon.rgb * 0.35 + frame.sunColour.rgb * 0.18;
	let flash = vec3f(0.65, 0.78, 1.0) * lightning * 1.8;
	let baseRgb = select(vec3f(0.75, 0.82, 0.92), vec3f(0.95, 0.97, 1.0), isSnow > 0.5);
	// (Widened streaks keep a little more than their share of light: a curtain of fine streaks reads brighter than the sum
	// of its pixels.)
	let alpha = select(0.45 + heavy * 0.15, 0.85, isSnow > 0.5) * fade * select(select(1.0, 0.8, isFar), 0.9, isDistant)
		* select(sqrt(thinned), thinned, isSnow > 0.5);
	// Distant streaks catch more of the sky's light than their size says (rain a little way off reads as a pale curtain
	// against the grey of the cloud and fog behind it, not as the same grey).
	let catchLight = select(1.0, 1.8, isDistant && isSnow < 0.5);
	out.colour = vec4f(baseRgb * (skyLight * catchLight + flash) * glint, alpha);
	return out;
}

// Distance from p to the segment a..b.
fn segment_distance(p: vec2f, a: vec2f, b: vec2f) -> f32
{
	let ab = b - a;
	let h = clamp(dot(p - a, ab) / dot(ab, ab), 0.0, 1.0);
	return length(p - a - ab * h);
}

// Coverage of a six-armed snow crystal in the unit disc: a small hexagonal centre, six tapering arms and two pairs of
// branches on each, which vary from flake to flake by seed. aa is the edge's softness in the same units (about a pixel).
fn snow_crystal(uv: vec2f, seed: f32, aa: f32) -> f32
{
	let r = length(uv);
	// Fold into one twelfth of the flake: p runs along an arm (+x) and to one side of it (+y, up to 30 degrees).
	let sector = 1.0471976;
	let angle = atan2(uv.y, uv.x);
	let folded = abs(angle - sector * round(angle / sector));
	let p = vec2f(cos(folded), sin(folded)) * r;

	let armLength = mix(0.78, 0.97, fract(seed * 7.13));
	let armWidth = mix(0.05, 0.075, fract(seed * 2.71)) * (1.0 - 0.45 * clamp(p.x / armLength, 0.0, 1.0));
	var d = segment_distance(p, vec2f(0.0), vec2f(armLength, 0.0)) - armWidth;

	// Branches leave the arm at 60 degrees, outwards; each is shorter than its distance from the centre so it stays in
	// this twelfth.
	let outwards = vec2f(0.5, 0.8660254);
	let inner = mix(0.3, 0.45, fract(seed * 3.77));
	let innerLength = inner * mix(0.55, 0.95, fract(seed * 5.31));
	d = min(d, segment_distance(p, vec2f(inner, 0.0), vec2f(inner, 0.0) + outwards * innerLength) - 0.04);
	let outer = mix(0.58, 0.72, fract(seed * 9.17));
	let outerLength = innerLength * mix(0.4, 0.7, fract(seed * 4.43));
	d = min(d, segment_distance(p, vec2f(outer, 0.0), vec2f(outer, 0.0) + outwards * outerLength) - 0.032);

	// A hexagonal centre (its edge's distance along the fold's 30 degree normal).
	let core = mix(0.1, 0.18, fract(seed * 6.07));
	d = min(d, dot(p, vec2f(0.8660254, 0.5)) - core);

	return 1.0 - smoothstep(-aa, aa, d);
}

@fragment
fn fs_precip(in: PrecipOut) -> @location(0) vec4f
{
	if (in.colour.a <= 0.001) { discard; }
	var mask: f32;
	if (in.isSnow > 0.5)
	{
		// A six-armed crystal where the flake is large enough on screen to show one, and a small soft dot where it is
		// only a few pixels across (where arms would shimmer).
		let r2 = dot(in.uv, in.uv);
		if (r2 >= 1.0) { discard; }
		let pixels = in.flake.x;
		let detail = smoothstep(3.0, 7.0, pixels);
		let dot_ = (1.0 - r2) * (1.0 - r2);
		var crystal = 0.0;
		if (detail > 0.0) { crystal = snow_crystal(in.uv, in.flake.y, 1.1 / max(pixels, 1.0)); }
		mask = mix(dot_, min(crystal + dot_ * 0.08, 1.0), detail);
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

// ---------- 3D rain splashes (surface-anchored expanding ring + parabolic bouncing droplets) ----------

struct SplashOut
{
	@builtin(position) position: vec4f,
	@location(0) uv: vec2f,
	@location(1) colour: vec4f,
	@location(2) @interpolate(flat) kind: f32,	// 0: horizontal impact ring, 1: 3D parabolic droplet
	@location(3) @interpolate(flat) age: f32,
};

@vertex
fn vs_rain_splash(@builtin(vertex_index) vertex: u32, @builtin(instance_index) instance: u32) -> SplashOut
{
	var out: SplashOut;
	out.position = vec4f(0.0, 0.0, 2.0, 1.0);
	out.colour = vec4f(0.0);
	out.kind = 0.0;
	out.age = 0.0;

	if (frame.weather.x <= 0.005 || frame.precipitationCover.w < 0.5) { return out; }

	const quadPos = array<vec2f, 6>(
		vec2f(-1.0, -1.0), vec2f(1.0, -1.0), vec2f(1.0, 1.0),
		vec2f(-1.0, -1.0), vec2f(1.0, 1.0), vec2f(-1.0, 1.0)
	);
	// 5 quads per splash: quad 0 is the expanding 3D surface ring, quads 1..4 are 4 bouncing 3D droplets.
	let subQuad = vertex / 6u;
	let corner = quadPos[vertex % 6u];
	out.uv = corner;

	let t = frame.time.x;
	let hDur = rand01(instance * 5u + 13u);
	let hPhase = rand01(instance * 5u + 29u);
	let duration = mix(0.28, 0.44, hDur);
	let phase = t / duration + hPhase;
	let cycle = u32(floor(phase));
	let age = fract(phase);
	out.age = age;

	// Re-randomise XZ each cycle inside a 32x32 wrapping world box around the camera (divides 65536 evenly).
	let boxSize = 32.0;
	let cycleSeed = instance * 17u + cycle * 911u;
	let seedXZ = vec2f(rand01(cycleSeed + 1u), rand01(cycleSeed + 2u)) * boxSize;
	let relXZ = (fract((seedXZ - frame.wrapped.xz) / boxSize) - 0.5) * boxSize;
	// Only where it rains (not snows) there; as many are kept of those drawn as the rain there would have.
	let weather = precipitation_at(relXZ);
	let rain = weather.x * (1.0 - weather.y);
	let drawn = frame.weather.x * select(1.0 - frame.weather.y, 1.0, frame.precipitationSnow.w > 0.5);
	if (rand01(cycleSeed + 5u) * drawn >= rain) { return out; }

	// Snap splash onto the highest rain-exposed surface in this column.
	let texel = vec2i(floor(relXZ - frame.precipitationCover.xy));
	let size = vec2i(textureDimensions(precipitationCoverMap));
	if (any(texel < vec2i(0)) || any(texel >= size)) { return out; }
	let top = textureLoad(precipitationCoverMap, texel, 0).r;
	if (top < -1.0e6) { return out; }

	let origin = vec3f(relXZ.x, top - frame.precipitationCover.z, relXZ.y);
	let dist = length(origin);
	let farFade = (1.0 - smoothstep(14.0, 24.0, dist)) * (1.0 - smoothstep(boxSize * 0.4, boxSize * 0.49, max(abs(relXZ.x), abs(relXZ.y))));
	let cloudFade = cloud_overhead(relXZ);
	let fade = farFade * cloudFade * min(rain * 1.4, 1.0);
	if (fade <= 0.005) { return out; }

	let heavy = smoothstep(0.65, 1.0, rain);
	let lightning = frame.weather.w;
	let skyLight = frame.ambient.rgb * 1.45 + frame.skyHorizon.rgb * 0.45 + frame.sunColour.rgb * 0.25;
	let flash = vec3f(0.65, 0.78, 1.0) * lightning * 2.0;
	let baseRgb = vec3f(0.84, 0.90, 0.97) * (skyLight + flash);

	if (subQuad == 0u)
	{
		// Expanding 3D splash ring just above the surface.
		if (age > 0.72) { return out; }
		let ringAge = age / 0.72;
		let radius = mix(0.025, 0.14 + heavy * 0.04, sqrt(ringAge));
		let worldVert = origin + vec3f(corner.x * radius, 0.02 + ringAge * 0.015, corner.y * radius);
		out.position = frame.viewProjection * vec4f(worldVert, 1.0);
		let alpha = (1.0 - ringAge) * (1.0 - ringAge) * (0.48 + heavy * 0.18) * fade;
		out.colour = vec4f(baseRgb, alpha);
		out.kind = 0.0;
		return out;
	}

	// Parabolic 3D bouncing droplet (quads 1..4).
	let dropIdx = subQuad - 1u;
	let dSeed = cycleSeed + dropIdx * 37u + 101u;
	let angle = (f32(dropIdx) + rand01(dSeed + 1u) * 0.85) * (pi * 0.5) + rand01(cycleSeed + 7u) * (pi * 2.0);
	let vHoriz = mix(0.32, 0.78, rand01(dSeed + 2u)) * (1.0 + heavy * 0.25);
	let vUp = mix(1.05, 1.95, rand01(dSeed + 3u)) * (1.0 + heavy * 0.25);
	let elapsed = age * duration;
	let gravity = 9.8;
	let dy = vUp * elapsed - 0.5 * gravity * elapsed * elapsed;
	if (dy < -0.01) { return out; }

	let dirXZ = vec2f(cos(angle), sin(angle));
	let pos = origin + vec3f(dirXZ.x * vHoriz * elapsed, max(dy, 0.0) + 0.018, dirXZ.y * vHoriz * elapsed);
	let vel = vec3f(dirXZ.x * vHoriz, vUp - gravity * elapsed, dirXZ.y * vHoriz);
	let velLen = length(vel);
	let upAxis = select(vec3f(0.0, 1.0, 0.0), vel / velLen, velLen > 1e-4);
	let viewDir = normalize(pos);
	let side = cross(viewDir, upAxis);
	let sideLen = length(side);
	let right = select(vec3f(1.0, 0.0, 0.0), side / sideLen, sideLen > 1e-4);

	// Slightly stretched along the droplet's 3D trajectory, shrinking gently near the end of its arc.
	let lifeFade = smoothstep(0.0, 0.08, age) * (1.0 - smoothstep(0.55, 1.0, age));
	let dropSize = mix(0.016, 0.026, rand01(dSeed + 4u)) * (1.0 + heavy * 0.2) * mix(0.65, 1.0, lifeFade);
	let stretch = 1.0 + min(velLen * 0.55, 1.35);
	let worldVert = pos + right * (corner.x * dropSize) + upAxis * (corner.y * dropSize * stretch);
	out.position = frame.viewProjection * vec4f(worldVert, 1.0);
	let alpha = lifeFade * (0.68 + heavy * 0.18) * fade;
	out.colour = vec4f(baseRgb, alpha);
	out.kind = 1.0;
	return out;
}

@fragment
fn fs_rain_splash(in: SplashOut) -> @location(0) vec4f
{
	if (in.colour.a <= 0.001) { discard; }
	let r2 = dot(in.uv, in.uv);
	if (r2 >= 1.0) { discard; }
	var mask: f32;
	if (in.kind < 0.5)
	{
		// Expanding 3D splash ring with a brief central impact crown flash.
		let r = sqrt(r2);
		let ring = exp(-pow((r - 0.72) * 5.2, 2.0));
		let core = (1.0 - smoothstep(0.0, 0.45, r)) * (1.0 - smoothstep(0.0, 0.25, in.age));
		mask = clamp(ring * 0.85 + core * 0.9, 0.0, 1.0);
	}
	else
	{
		// Soft glistening 3D droplet bead.
		mask = (1.0 - r2) * (1.0 - r2);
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
