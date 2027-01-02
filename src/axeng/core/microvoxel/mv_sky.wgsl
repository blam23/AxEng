// The sky itself, over the pixels that nothing was seen in. Goes after everything that `compose` needs.

@compute @workgroup_size(8, 8)
fn show_sky(@builtin(global_invocation_id) id: vec3u)
{
	if (any(id.xy >= frame.size.xy) || textureLoad(seenKeys, id.xy, 0).y != 0u) { return; }
	let d = normalize(pixel_ray(vec2f(id.xy) + 0.5));
	// Mirrors look steeply up and need no more than what is overhead. Here it goes on to the horizon, where it all draws together.
	let high = max(d.y, 0.0) + 0.06;
	let far = d.xz * (9.0 / high);
	let p = frame.camera.xyz;
	let shifted = p + vec3f(1.0, 0.0, 1.0) * (far - d.xz / max(d.y, 0.25) * 9.0).xxy * frame.sunColour.w;
	var colour = mix(frame.skyHorizon.rgb, mirrored_sky(shifted, d), smoothstep(0.0, 0.16, d.y));
	// The sun, and its light in the air round it.
	let overcast = max(smoothstep(0.7, 1.0, frame.skyTop.w), clamp(frame.weather.w, 0.0, 1.0));
	let towards = max(dot(d, frame.sun.xyz), 0.0);
	let disc = smoothstep(cos(frame.sun.w * 1.6 + 0.004), cos(frame.sun.w + 0.001), towards);
	colour += frame.sunColour.rgb * ((pow(towards, 24.0) * 0.16 + pow(towards, 400.0) * 0.9 + disc * 8.0) * (1.0 - overcast * 0.92));
	// Below the horizon there is only haze.
	colour *= mix(1.0, 0.45, smoothstep(0.0, 0.5, -d.y));

	// From here on as for everything else.
	let aside = (vec2f(id.xy) + 0.5) / vec2f(frame.size.xy) * 2.0 - 1.0;
	colour *= 1.0 - frame.finish.y * smoothstep(0.35, 1.9, dot(aside, aside));
	let luma = brightness(colour) * frame.finish.x;
	colour *= mix(frame.shadowTint.rgb, frame.highlightTint.rgb, smoothstep(0.05, 0.85, luma));
	if (textureLoad(tileStyled, id.xy >> vec2u(3u), 0).x != 0u)
	{
		let line = outline(id.xy, 0u, 1e6);
		colour = mix(colour, line.rgb / frame.finish.x, line.a);
	}
	textureStore(colourOut, id.xy, vec4f(colour, 1.0));
}
