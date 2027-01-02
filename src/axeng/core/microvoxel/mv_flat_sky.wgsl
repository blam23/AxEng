// The ordinary sky: clouds as a pattern overhead. mv_clouds.wgsl takes its place where they are to have depth.

// The sky with what is in it, for whatever mirrors it. The clouds are low, or a narrow view would only ever see one of them.
fn mirrored_sky(p: vec3f, d: vec3f) -> vec3f
{
	var out = sky(d);
	let time = frame.finish.z;
	let storm = clamp(frame.weather.w, 0.0, 1.0);
	let at = p.xz / frame.sunColour.w + d.xz / max(d.y, 0.25) * 9.0;
	var cover = 0.0;
	if (frame.skyTop.w > 0.0 || storm > 0.0)
	{
		let cc = cloud_cover(at, time, frame.skyTop.w, storm);
		cover = cc.x;
		let thick = cc.y;
		// Bright where they are thin in fair weather; heavy slate-dark underbellies during a storm.
		let fair = (frame.skyHorizon.rgb * 1.3 + frame.sunColour.rgb * 0.13) * (1.0 - 0.35 * thick);
		let dark = mix(frame.skyHorizon.rgb * 0.72, frame.skyTop.rgb * 0.22, thick);
		out = mix(out, mix(fair, dark, storm), cover);
	}
	return out + star_light(at) * (1.0 - cover);
}
