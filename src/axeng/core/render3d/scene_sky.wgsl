// The sky: a full screen triangle at the far plane (reverse depth 0), drawn after opaque geometry so only uncovered
// pixels pay for it. By night (SceneEnvironment::starBrightness) it adds stars, a galaxy band, shooting stars and a moon
// with phases; all of that is only drawn here, never in the fog's or reflections' idea of the sky.

struct SkyOut
{
	@builtin(position) position: vec4f,
	@location(0) ndc: vec2f,
};

@vertex
fn vs_sky(@builtin(vertex_index) index: u32) -> SkyOut
{
	let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
	let ndc = uv * 2.0 - 1.0;
	var out: SkyOut;
	out.position = vec4f(ndc, 0.0, 1.0);
	out.ndc = ndc;
	return out;
}

// Hashing and noise from integers, so the same cell gives the same stars on every device.
fn pcg3(vin: vec3u) -> vec3u
{
	var v = vin * 1664525u + 1013904223u;
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v ^= v >> vec3u(16u);
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	return v;
}

// Three values in [0, 1) for the integer cell containing p.
fn hash33(p: vec3f) -> vec3f
{
	return vec3f(pcg3(bitcast<vec3u>(vec3i(floor(p))))) / 4294967295.0;
}

fn value_noise(p: vec3f) -> f32
{
	let i = floor(p);
	let f = fract(p);
	let u = f * f * (3.0 - 2.0 * f);
	let a = hash33(i).x;
	let b = hash33(i + vec3f(1.0, 0.0, 0.0)).x;
	let c = hash33(i + vec3f(0.0, 1.0, 0.0)).x;
	let d = hash33(i + vec3f(1.0, 1.0, 0.0)).x;
	let e = hash33(i + vec3f(0.0, 0.0, 1.0)).x;
	let g = hash33(i + vec3f(1.0, 0.0, 1.0)).x;
	let h = hash33(i + vec3f(0.0, 1.0, 1.0)).x;
	let k = hash33(i + vec3f(1.0, 1.0, 1.0)).x;
	return mix(mix(mix(a, b, u.x), mix(c, d, u.x), u.y), mix(mix(e, g, u.x), mix(h, k, u.x), u.y), u.z);
}

fn fbm(p: vec3f) -> f32
{
	var sum = 0.0;
	var amplitude = 0.5;
	var q = p;
	for (var i = 0; i < 5; i++)
	{
		sum += amplitude * value_noise(q);
		q = q * 2.03 + vec3f(5.2, 1.3, 3.7);
		amplitude *= 0.5;
	}
	return sum;
}

fn rotate_about(v: vec3f, axis: vec3f, angle: f32) -> vec3f
{
	let c = cos(angle);
	let s = sin(angle);
	return v * c + cross(axis, v) * s + axis * dot(axis, v) * (1.0 - c);
}

// One layer of stars: the sphere cut into cells, each with at most one star at a hashed place. Stars have a magnitude
// (a few bright, most faint) and a colour from blue-white through white to orange, and twinkle a little. A star is never
// drawn smaller than a pixel; it then gives up brightness instead, so it does not crawl or vanish as the view turns.
fn star_layer(d: vec3f, pixel: f32, scale: f32, density: f32, size: f32, power: f32, bright: f32, seed: f32, boost: f32) -> vec3f
{
	let p = d * scale;
	let cell = floor(p);
	let h = hash33(cell + seed);
	let h2 = hash33(cell + seed + 17.0);
	if (h2.x > min(density * boost, 1.0)) { return vec3f(0.0); }
	let centre = cell + 0.2 + 0.6 * h;
	let offset = length(p - centre);
	let radius = max(size, pixel * scale * 0.8);
	let falloff = 1.0 - smoothstep(0.0, radius, offset);
	let energy = min(1.0, size / radius) * 1.6;
	let magnitude = bright * (0.1 + pow(h2.y, power) * 2.9);
	let warmth = h2.z;
	// A saturated spread of stellar colours: deep blue, blue-white, white, yellow, orange, red.
	var tint = mix(vec3f(0.35, 0.52, 1.0), vec3f(0.62, 0.8, 1.0), smoothstep(0.0, 0.2, warmth));
	tint = mix(tint, vec3f(1.0, 0.97, 0.92), smoothstep(0.2, 0.42, warmth));
	tint = mix(tint, vec3f(1.0, 0.88, 0.4), smoothstep(0.48, 0.68, warmth));
	tint = mix(tint, vec3f(1.0, 0.55, 0.22), smoothstep(0.8, 0.93, warmth));
	tint = mix(tint, vec3f(1.0, 0.28, 0.2), smoothstep(0.975, 1.0, warmth));
	// Saturate, so the colour survives bright values being squeezed towards white by the tonemap.
	tint = pow(tint, vec3f(1.8));
	tint = tint / max(max(tint.r, tint.g), tint.b);
	let twinkle = 1.0 + 0.22 * sin(frame.time.x * (2.0 + 7.0 * h.x) + h.y * 40.0) * (0.4 + 0.6 * h.z);
	return tint * falloff * falloff * energy * magnitude * twinkle;
}

// How much of the galaxy band lies in a direction (the celestial sphere's own, not the view's).
fn galaxy_band(d: vec3f) -> f32
{
	let pole = normalize(vec3f(0.35, 0.82, 0.45));
	return exp(-pow(dot(d, pole) / 0.15, 2.0));
}

// The galaxy: a bright core fading along a band, with star clouds, dark dust lanes and faint tinted gas.
fn galaxy(d: vec3f) -> vec3f
{
	let pole = normalize(vec3f(0.35, 0.82, 0.45));
	let c0 = vec3f(1.0, 0.1, -0.3);
	let core = normalize(c0 - pole * dot(c0, pole));
	let band = galaxy_band(d);
	let towardsCore = pow(max(dot(d, core), 0.0), 2.0);
	// The star clouds and dust lanes only matter where the band is (their noise is the costly part of the sky): away
	// from it (the most of the sky) they would add less than a thousandth of the band's brightness.
	var starLight = vec3f(0.0);
	if (band > 0.003)
	{
		let clouds = fbm(d * 5.0);
		let lanes = smoothstep(0.42, 0.68, fbm(d * 11.0 + vec3f(11.0)));
		let density = band * (0.3 + 1.0 * towardsCore) * (0.35 + 1.1 * clouds) * (1.0 - 0.8 * lanes);
		let colour = mix(vec3f(0.5, 0.62, 1.0), vec3f(0.95, 0.85, 0.75), clamp(towardsCore * 1.1, 0.0, 1.0));
		starLight = colour * density * 0.032;
	}
	// Faint gas, out of the band as well (nothing where its noise is under the threshold's start).
	let gasNoise = fbm(d * 2.4 + vec3f(7.0));
	var gasLight = vec3f(0.0);
	if (gasNoise > 0.55)
	{
		let gas = smoothstep(0.55, 0.95, gasNoise);
		let gasColour = mix(vec3f(0.55, 0.2, 0.7), vec3f(0.15, 0.5, 0.65), fbm(d * 1.7 + vec3f(3.0)));
		gasLight = gasColour * gas * 0.006 * (0.4 + band);
	}
	return starLight + gasLight;
}

// A shooting star: every few seconds one slot has a streak across a patch of sky, bright at its head with a fading tail.
fn shooting_star(direction: vec3f) -> f32
{
	let rate = frame.starParams.z;
	if (rate <= 0.0) { return 0.0; }
	let period = 6.0 / rate;
	let t = frame.time.x / period;
	let slot = floor(t);
	let local = fract(t) * period;
	let life = 0.8;
	if (local > life) { return 0.0; }
	let progress = local / life;
	let h = hash33(vec3f(slot, 1.0, 2.0));
	let h2 = hash33(vec3f(slot, 3.0, 4.0));
	if (h.z > 0.65) { return 0.0; }
	let start = normalize(vec3f(h.x * 2.0 - 1.0, 0.3 + 0.6 * h.y, h2.x * 2.0 - 1.0));
	let along = normalize(cross(start, h2 * 2.0 - 1.0));
	let head = normalize(start + along * progress * 0.4);
	let tail = normalize(start + along * max(progress - 0.3, 0.0) * 0.4);
	let line = head - tail;
	let u = clamp(dot(direction - tail, line) / max(dot(line, line), 1e-9), 0.0, 1.0);
	let miss = length(direction - (tail + line * u));
	let streak = 1.0 - smoothstep(0.0, 0.0016, miss);
	return streak * u * u * sin(progress * 3.14159) * 14.0;
}

// Cellular impact craters on a 3D unit sphere: returns (heightDelta, rimBright) where depressed bowls are negative
// and raised crater rims are positive.
fn moon_crater_layer(p: vec3f) -> vec2f
{
	let base = vec3i(floor(p));
	var minD = 4.0;
	var secondD = 4.0;
	for (var dz = -1; dz <= 1; dz++)
	{
		for (var dy = -1; dy <= 1; dy++)
		{
			for (var dx = -1; dx <= 1; dx++)
			{
				let cell = base + vec3i(dx, dy, dz);
				let h = vec3f(pcg3(bitcast<vec3u>(cell))) / 4294967295.0;
				let pt = vec3f(cell) + 0.18 + 0.64 * h;
				let d = length(pt - p);
				if (d < minD)
				{
					secondD = minD;
					minD = d;
				}
				else if (d < secondD)
				{
					secondD = d;
				}
			}
		}
	}
	// Smooth bowl inside r < 0.36, crisp raised rim around r ~ 0.38..0.46, flat terrain outside.
	let bowl = smoothstep(0.0, 0.36, minD);
	let rim = exp(-pow((minD - 0.39) * 11.0, 2.0));
	let height = (bowl - 1.0) * 0.55 + rim * 0.22;
	return vec2f(height, rim);
}

// The moon: a tidally-locked lit sphere with dark basaltic maria, multi-scale relief-shaded impact craters, crisp
// anti-aliased limb, realistic Lommel-Seeliger regolith shading (bright right to the edge at full moon, rugged crater
// shadows along the terminator), and cool earthshine on its night side.
fn moon(direction: vec3f) -> vec4f
{
	let m = frame.moonDirection.xyz;
	let cosRadius = frame.moonDirection.w;
	let towards = dot(direction, m);
	let mOn = frame.moonColour.r + frame.moonColour.g + frame.moonColour.b > 0.0;
	// Keep derivatives in uniform control flow for crisp disc anti-aliasing.
	let right = normalize(cross(m, vec3f(0.0, 1.0, 0.0)));
	let up = cross(right, m);
	let radius = sqrt(max(1.0 - cosRadius * cosRadius, 1e-12));
	let x = dot(direction, right) / radius;
	let y = dot(direction, up) / radius;
	let r2 = x * x + y * y;
	let aa = clamp(fwidth(r2) * 1.25, 0.004, 0.08);
	if (!mOn || towards < cosRadius - 0.004 || r2 >= 1.0) { return vec4f(0.0); }

	let cover = 1.0 - smoothstep(1.0 - aa, 1.0, r2);
	let z = sqrt(max(1.0 - r2, 0.0));
	// Local tidally-locked sphere point (so maria and craters never swim as the moon crosses the sky).
	let local = vec3f(x, y, z);
	let normal = right * x + up * y - m * z;

	// Broad lunar maria (dark basaltic plains) warped organically, concentrated slightly toward the upper-left/center.
	let warp = vec3f(fbm(local * 2.1 + vec3f(3.7, 1.2, 5.4)), fbm(local * 2.1 + vec3f(8.1, 4.9, 2.3)), 0.0) - 0.5;
	let mariaNoise = fbm((local + warp * 0.45) * 2.4 + vec3f(1.4, -0.8, 2.1));
	let bias = smoothstep(-0.6, 0.55, local.y * 0.45 - local.x * 0.35);
	let maria = smoothstep(0.46, 0.64, mariaNoise + bias * 0.14);

	// Multi-scale impact craters with finite-difference normal perturbation for real relief along the terminator.
	let cLarge = moon_crater_layer(local * 3.8 + vec3f(2.1, 4.7, 1.3));
	let cMed = moon_crater_layer(local * 9.5 + vec3f(6.4, 1.9, 8.2));
	let h0 = cLarge.x * 0.65 + cMed.x * 0.35;
	let eps = 0.015;
	let cLx = moon_crater_layer((local + vec3f(eps, 0.0, 0.0)) * 3.8 + vec3f(2.1, 4.7, 1.3)).x;
	let cMx = moon_crater_layer((local + vec3f(eps, 0.0, 0.0)) * 9.5 + vec3f(6.4, 1.9, 8.2)).x;
	let cLy = moon_crater_layer((local + vec3f(0.0, eps, 0.0)) * 3.8 + vec3f(2.1, 4.7, 1.3)).x;
	let cMy = moon_crater_layer((local + vec3f(0.0, eps, 0.0)) * 9.5 + vec3f(6.4, 1.9, 8.2)).x;
	let dhx = ((cLx * 0.65 + cMx * 0.35) - h0) / eps;
	let dhy = ((cLy * 0.65 + cMy * 0.35) - h0) / eps;
	// Maria are flooded lava plains (smoother); highlands are heavily cratered.
	let relief = mix(0.14, 0.04, maria);
	let bumpN = normalize(normal - right * (dhx * relief) - up * (dhy * relief));

	// Regolith micro-texture & subtle highland/maria colour contrast.
	let dust = fbm(local * 18.0 + vec3f(11.3, 5.7, 3.1));
	let highlandCol = vec3f(1.00, 0.98, 0.94) * (0.86 + 0.24 * dust + cLarge.y * 0.14 + cMed.y * 0.10);
	let mariaCol = vec3f(0.42, 0.45, 0.50) * (0.85 + 0.25 * dust + cMed.y * 0.06);
	let albedo = mix(highlandCol, mariaCol, maria);

	// Dusty regolith shading: Lommel-Seeliger-like response (bright nearly all the way to the limb at full moon,
	// crisp crater-shadowed terminator on crescent/gibbous phases).
	let sunDir = frame.moonLight.xyz;
	let nlMacro = dot(normal, sunDir);
	let nlBump = dot(bumpN, sunDir);
	let macroShadow = smoothstep(-0.04, 0.08, nlMacro);
	let diffuse = max(nlBump, 0.0) / (max(nlBump, 0.0) + max(z, 0.15) * 0.45 + 0.12);
	let lit = diffuse * macroShadow * 1.25;
	let limb = 0.88 + 0.12 * sqrt(z);
	let earthshine = vec3f(0.55, 0.72, 1.0) * 0.018 * (1.0 - macroShadow);
	let radiance = frame.moonColour.rgb * albedo * limb * (vec3f(lit) + earthshine);
	return vec4f(radiance, cover);
}

@fragment
fn fs_sky(in: SkyOut) -> SceneSurface
{
	// A point on the far side of the view; the camera sits at the origin.
	let far = frame.inverseViewProjection * vec4f(in.ndc, 1e-7, 1.0);
	let direction = normalize(far.xyz / far.w);
	// How big a pixel is on the sphere (derivatives are taken here, in uniform control flow).
	let pixel = length(fwidth(direction));
	var colour = sky_colour(direction);
	// The sun's disc.
	let towardsSun = dot(direction, frame.sunDirection.xyz);
	let disc = smoothstep(frame.sunDirection.w, frame.sunDirection.w + 0.0002, towardsSun);
	colour += frame.sunColour.rgb * disc * 40.0;

	let starLevel = frame.starParams.x;
	let moonOn = frame.moonColour.r + frame.moonColour.g + frame.moonColour.b > 0.0;
	var moonWash = 1.0;
	if (moonOn)
	{
		// The moon's glare drowns the stars near it.
		moonWash = mix(1.0, 0.12, smoothstep(0.9, 0.998, dot(direction, frame.moonDirection.xyz)));
	}
	if (starLevel > 0.0 && direction.y > -0.05)
	{
		// The celestial sphere turns about its axis.
		let d = rotate_about(direction, normalize(frame.starAxis.xyz), frame.starAxis.w);
		let horizon = smoothstep(-0.02, 0.22, direction.y);
		let band = galaxy_band(d);
		var stars = star_layer(d, pixel, 22.0, 0.30, 0.045, 7.0, 1.6, 0.0, 1.0);
		stars += star_layer(d, pixel, 58.0, 0.20, 0.05, 5.0, 0.55, 31.0, 1.0);
		stars += star_layer(d, pixel, 140.0, 0.30, 0.07, 3.0, 0.3, 67.0, 0.7 + 2.5 * band);
		stars += star_layer(d, pixel, 260.0, 0.25, 0.08, 2.0, 0.2, 101.0, 0.4 + 2.5 * band);
		let sky = stars * starLevel + galaxy(d) * frame.starParams.y;
		colour += sky * horizon * moonWash;
		colour += vec3f(0.85, 0.92, 1.0) * shooting_star(direction) * starLevel * horizon * moonWash;
	}
	if (moonOn)
	{
		let moonSample = moon(direction);
		colour = mix(colour, moonSample.rgb, moonSample.a);
		// A glow round it.
		let c = max(dot(direction, frame.moonDirection.xyz), 0.0);
		colour += frame.moonColour.rgb * (pow(c, 4000.0) * 0.12 + pow(c, 300.0) * 0.01) * (1.0 - moonSample.a);
	}
	var out: SceneSurface;
	out.colour = vec4f(colour, 1.0);
	out.surface = vec4f(0.5, 0.5, 1.0, 0.0);
	// Directions at infinity move only as the camera turns.
	let current = frame.unjitteredViewProjection * vec4f(direction, 0.0);
	let previous = frame.previousViewProjection * vec4f(direction, 0.0);
	out.motion = vec4f(motion_vector(current, previous), 1.0, 0.0);
	return out;
}
