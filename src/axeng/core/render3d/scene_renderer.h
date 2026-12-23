#pragma once

// Renders a 3D scene into high dynamic range targets and tone maps it into the window's frame. Layers (such as the
// voxel renderer) draw into the scene's passes; the renderer adds the sky, distance fog, screen-space reflections,
// light shafts, temporal anti-aliasing, automatic exposure and bloom, and resolves tone mapping. Hook it to
// Window::get_scene_underlay_event_handler(). See docs/3d.md.

#include "axeng/core/render3d/camera3d.h"
#include "axeng/core/render3d/indirect_light.h"
#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ax
{
	struct WindowSceneUnderlayEvent;

	enum class TonemapOperator : std::uint32_t
	{
		AcesFitted = 0,	// Narkowicz's fit of the ACES film curve
		AgX = 1,	// Troy Sobotka's AgX (Benjamin Wrensch's polynomial fit), gentle highlight desaturation
		Reinhard = 2,	// extended Reinhard on luminance, white point from `white`
		Uncharted2 = 3,	// John Hable's filmic curve
		Neutral = 4,	// Khronos PBR Neutral: keeps base colours, compresses highlights
		Clamp = 5,	// no curve (for debugging exposure)
	};
	constexpr std::uint32_t tonemap_operator_count{ 6 };
	const char* tonemap_operator_name(TonemapOperator op) noexcept;

	struct TonemapSettings
	{
		TonemapOperator op{ TonemapOperator::AgX };
		// Scene colour is multiplied by 2^exposure (stops) before the curve (on top of the automatic exposure).
		float exposure{ 0.0f };
		// The scene value that maps to white (Reinhard, Uncharted 2).
		float white{ 11.2f };
		float contrast{ 1.0f };
		float saturation{ 1.12f };

		// Automatic exposure: the frame's average luminance (from a histogram, leaving out the darkest and brightest
		// pixels) is brought towards `exposureKey`, within autoExposureMin..autoExposureMax stops, easing at
		// adaptBrighten / adaptDarken per second (eye adaptation). The limits keep a dark scene dark (night stays night).
		bool autoExposure{ true };
		float exposureKey{ 0.5f };
		float autoExposureMin{ -2.0f };
		float autoExposureMax{ 2.0f };
		float adaptBrighten{ 1.2f };
		float adaptDarken{ 2.5f };

		// Bloom: light spreads round bright things, in proportion to their energy (no threshold). `bloomStrength` is
		// the share of the blurred image mixed in.
		bool bloom{ true };
		float bloomStrength{ 0.05f };
	};

	// Lighting and atmosphere for the frame. Colours are linear and may exceed 1 (radiance).
	struct SceneEnvironment
	{
		glm::vec3 sunDirection{ 0.3f, 0.8f, 0.5f };	// towards the sun; normalised by the renderer
		glm::vec3 sunColour{ 2.7f, 2.55f, 2.3f };
		glm::vec3 skyZenith{ 0.16f, 0.34f, 0.85f };
		glm::vec3 skyHorizon{ 0.55f, 0.7f, 0.92f };
		glm::vec3 groundColour{ 0.3f, 0.28f, 0.25f };
		// Light from the sky on surfaces, scaled by their ambient occlusion and sky light.
		glm::vec3 ambient{ 0.22f, 0.27f, 0.37f };
		// Exponential distance fog towards the sky colour in the view direction.
		float fogDensity{ 0.00035f };
		// Fog thins with height above fogHeight (per block), so mountains rise out of it.
		float fogHeightFalloff{ 0.02f };
		float fogHeight{ 64.0f };
		float sunDiscSize{ 0.9995f };	// cosine of the sun disc's angular radius
		// Sun shadows: cascaded shadow maps reaching this far from the camera (0 turns them off).
		float shadowDistance{ 256.0f };
		float shadowStrength{ 1.0f };
		// Light shafts through the air (scattering in the shadowed fog), 0 for none.
		float lightShafts{ 1.0f };
		// How much of the sky's light the fog scatters towards the eye (1 in the open .. 0 deep in a cave, where the air is
		// dark): the fog's colour is the sky's times this, and so are the light shafts.
		float fogLight{ 1.0f };
		// Voxel light (see VoxelRenderer): radiance of full block light, and the least of the sky's light that reaches
		// places the sky cannot see (so caves are dark but not black).
		float blockLight{ 2.2f };
		float darkestSkyLight{ 0.015f };
		// A hotspot round glowing blocks in the block light: where the brightest channel `b` (0..1) is above
		// `blockLightHotspotFrom`, the light counts 1 + blockLightHotspot * (b - from)^2 times. Block light falls off a level a
		// block, flat by a light's side; real light (and the indirect light's radiance cascades) falls off as the inverse
		// square, bright close by. Zero for none.
		float blockLightHotspot{ 0.0f };
		float blockLightHotspotFrom{ 0.6f };
		// Share of baked block light's radiance kept inside the indirect light volume while radiance cascades are
		// active (0..1): 0 replaces baked block light completely inside the volume; a positive value blends the two so
		// lighting transitions smoothly across the volume's edge.
		float blockLightInCascades{ 0.0f };
		// How much solid voxels inside the indirect light volume are lit by normals taken from the shape of the voxels round
		// each point rather than their faces' own (0 not at all .. 1): blocks lit as if they were smooth.
		float softVoxelNormals{ 0.0f };
		// Screen-space ambient occlusion: up close in the creases of small detail and between blocks, and on coarse scaled
		// voxel sections (distant terrain), whose baked occlusion is mostly off.
		bool ambientOcclusion{ true };
		// Reflections, on surfaces smoother than `reflectionRoughness`: of what is on the screen or, with a quality above 0,
		// of the voxels round the camera too, whether on the screen or not (traced through IndirectLight's volume, which
		// needs its chunk source): 1 only where the screen has nothing and not far, 2 always, 3 further, and scattered on
		// rough surfaces.
		bool reflections{ true };
		int reflectionQuality{ 0 };
		float reflectionRoughness{ 0.6f };
		// Temporal anti-aliasing: the projection is jittered and frames are blended with the reprojected history.
		bool temporalAntiAliasing{ true };
		// The camera is inside a translucent body (under water): its surfaces are seen from within.
		bool cameraInVolume{ false };
		// Wind for blocks that sway (BlockAppearance::sway): x and y are the wind's direction along the world's x and z
		// times its strength (about 1 is a breeze, 2 a gale), z is how gusty it is (0..1), w is 1 to move vertices at
		// all (0 keeps everything still).
		glm::vec4 wind{ 0.0f };
		// Volumetric clouds: a raymarched layer between cloudBase and cloudBase + cloudThickness (world Y).
		// cloudCoverage 0 disables clouds; 0.35..0.55 is fair weather, 0.75..0.95 overcast/storm.
		bool clouds{ true };
		// The main view is drawn at this fraction of the window's size in each direction (0.4 to 1) and scaled up when it is
		// tone mapped, to spend less on a large window. 1 draws at the window's size.
		float renderScale{ 1.0f };
		// The clouds and light shafts are drawn at 1/this of the scene's size in each direction (1 to 8), then upsampled:
		// both are soft and costly per pixel.
		std::uint32_t volumetricDivisor{ 3 };
		float cloudCoverage{ 0.0f };
		float cloudDensity{ 1.0f };
		float cloudBase{ 240.0f };
		float cloudThickness{ 90.0f };
		// How many blocks above cloudBase the flat bases of light, fair-weather clouds sit (heavy, dark ones sink to
		// cloudBase itself), for a deck that spans every kind of cloud.
		float cloudFairLift{ 0.0f };
		// The way the weather drifts (world x and z; need not be unit length): storms carry their shelf cloud on that side
		// and their anvil blows out over it.
		glm::vec2 cloudHeading{ 1.0f, 0.0f };
		// Shadow cast by clouds onto surfaces and light shafts (0 none .. 1 full).
		float cloudShadowStrength{ 0.75f };
		// How dark and heavy the cloud undersides are (0 bright cumulus .. 1 dark storm clouds).
		float cloudDarkness{ 0.0f };
		// Horizontal drift of the cloud field in world blocks: the clouds' own space is world XZ minus this. Kept in double
		// so a drift that only ever grows stays exact.
		glm::dvec2 cloudOffset{ 0.0 };
		// 3D precipitation around the camera: intensity (0 none .. 1 heavy), snowMix (0 rain .. 1 snow),
		// and innerRadius (distance from camera where particles fade in). Open ground (by the precipitation cover, see
		// PrecipitationCover, else by its sky light) looks wet with splashes in rain, and whitens on top in snow. With a
		// cloud weather map (CloudWeatherMap), how heavy it is from place to place comes from the map, and `precipitation`
		// is only the heaviest anywhere near the camera (how much to draw round it); likewise with a snow map
		// (PrecipitationSnowMap), whether it is rain or snow comes from that map instead of `precipitationSnow`.
		float precipitation{ 0.0f };
		float precipitationSnow{ 0.0f };
		float precipitationInnerRadius{ 1.5f };
		// Lightning strike: top world position (in the cloud layer), ground Y, flash intensity (0 none .. 1+ peak),
		// and bolt seed (0 for in-cloud sheet lightning only, non-zero for a jagged ground bolt).
		glm::dvec3 lightningPosition{};
		float lightningGroundY{ 64.0f };
		float lightningIntensity{ 0.0f };
		std::uint32_t lightningSeed{ 0 };
		// A night sky, drawn where the sky shows: hashed point stars (blue-white to orange, twinkling, fainter near the
		// horizon), a faint galaxy band with dust lanes and tinted clouds of gas, and now and then a shooting star. They
		// are fixed to a celestial sphere that turns about `skyAxis` by `skyAngle` radians, so they wheel across the night.
		// 0 turns the stars off (by day, or under water); clouds and geometry cover them as they do the sky.
		float starBrightness{ 0.0f };
		float galaxyBrightness{ 0.0f };
		// How often shooting stars come (0 none, 1 about one every few seconds).
		float shootingStars{ 0.0f };
		glm::vec3 skyAxis{ 0.2f, 0.9f, 0.4f };
		float skyAngle{ 0.0f };
		// The moon: a disc of the given colour (radiance of its lit side; black for no moon) and angular size (cosine of
		// its radius) towards moonDirection, with surface markings, lit from `moonLightDirection` (towards the sun), so
		// it shows its phase: full when the light comes from behind the viewer, a crescent when from beside it.
		glm::vec3 moonDirection{ 0.0f, -1.0f, 0.0f };
		glm::vec3 moonColour{ 0.0f };
		float moonSize{ 0.99985f };
		glm::vec3 moonLightDirection{ 0.0f, 1.0f, 0.0f };
		// A sunrise or sunset: a glow of orange along the horizon, pink and violet above it, a pale arch opposite and a warm
		// halo round the sun, towards twilightDirection (towards the sun, which may be below the horizon) and as strong as
		// `twilight` (0 none, 1 full). It is part of the sky's colour, so the fog and reflections take it too.
		glm::vec3 twilightDirection{ 0.0f, -1.0f, 0.0f };
		float twilight{ 0.0f };
		TonemapSettings tonemap{};
	};

	// Weather that differs from place to place over the clouds (SceneRenderer::set_cloud_weather): a grid of texels in the
	// clouds' own space (world XZ minus SceneEnvironment::cloudOffset), so it drifts with them. Where it is set, the
	// clouds take their coverage, density and darkness from it instead of the environment's (which then only switch the
	// clouds on and off and give the deck's full extent: thin cover fills only its lower part), and grey veils of rain hang
	// below them where it rains (beyond the precipitation drawn round the camera). Outside the grid, its edge carries on.
	struct CloudWeatherMap
	{
		// Fine enough that the edge of rain near the camera (whose particles and wet ground take how heavy it is from here)
		// is where it should be, not smeared over a hundred blocks or more.
		static constexpr std::uint32_t texels{ 512 };
		// Texel (0, 0)'s least corner, and how many blocks each texel spans.
		glm::dvec2 origin{};
		double cell{ 24.0 };
		// texels * texels values, row by row along x then z: x coverage (0..1), y density (as SceneEnvironment::cloudDensity),
		// z darkness (0..1), w precipitation (0 none .. 1 heavy).
		std::vector<glm::vec4> weather{};
	};

	// What stops precipitation round the camera (SceneRenderer::set_precipitation_cover): for each world column of a grid,
	// the height (world Y) of the top of the highest thing that rain and snow cannot pass, glass roofs included. Particles
	// below it are not drawn, and surfaces below it stay dry. Outside the grid, or without one, surfaces go by their sky
	// light and particles fall everywhere.
	struct PrecipitationCover
	{
		// As far as precipitation is drawn round the camera (about 128 blocks), with room to centre it on whole chunks.
		static constexpr std::uint32_t texels{ 288 };
		// Texel (0, 0)'s world column.
		glm::ivec2 origin{};
		// texels * texels heights, row by row along x then z; open sky is any height below the world (such as -1e9).
		std::vector<float> tops{};
	};

	// How much of the precipitation falls as snow from place to place (SceneRenderer::set_precipitation_snow): a grid of
	// texels in world XZ, so a cold place is snowy and a warm one wet however the camera moves between them. Where it is
	// set, particles and surfaces take their snow mix from it instead of SceneEnvironment::precipitationSnow. Outside the
	// grid, its edge carries on.
	struct PrecipitationSnowMap
	{
		static constexpr std::uint32_t texels{ 128 };
		// Texel (0, 0)'s least corner, and how many blocks each texel spans.
		glm::dvec2 origin{};
		double cell{ 16.0 };
		// texels * texels values, row by row along x then z: 0 rain .. 1 snow.
		std::vector<float> snow{};
	};

	// A light at a point, set per frame with SceneRenderer::point_lights().
	struct ScenePointLight
	{
		glm::dvec3 position{};
		glm::vec3 colour{};	// radiance at one block's distance
		float radius{ 16.0f };	// no light beyond this
		// Cast shadows (the nearest SceneRenderer::max_shadowed_point_lights that ask for them, in the main view): a cube of
		// shadow maps round it, out to its radius. Nothing within `shadowNear` of it casts one (the light's own fitting).
		bool shadows{ false };
		float shadowNear{ 0.55f };
		// How much its shadow also darkens the voxel light round it (0..1), fading out towards its radius: for a light
		// standing in for a glowing block, whose voxel light (spread round corners, without shadows) is mostly its own.
		float voxelShadow{ 0.0f };
	};

	// Which of its shadow casters a layer draws into a shadow pass. Maps of what holds still are kept between frames (and
	// only redrawn now and then, or when it changes); what moves is drawn over a copy of them every frame.
	enum class ShadowCasters : std::uint32_t
	{
		All = 0,
		Still = 1,
		Moving = 2,
	};

	// What a shadow map is cast from.
	enum class ShadowSource : std::uint32_t
	{
		Sun = 0,	// a cascade: orthographic
		Point = 1,	// a face of a point light's cube: perspective, out to its radius
	};

	// One shadow map being drawn (a cascade of the sun's, or a face of a point light's): what a layer draws into it,
	// camera-relative like the scene.
	struct ShadowCascade
	{
		glm::mat4 viewProjection;
		// The sun's cascade (0 nearest); for a point light, its index among the shadowed ones.
		std::uint32_t index;
		// Which shadow map is being drawn (below SceneRenderer::max_shadow_slots): a cascade has one for each of the two sun
		// directions being blended between, so a layer keeping data per draw keys it by this, and what it keeps per cascade
		// (culling lists) by index. Point lights' faces follow the sun's.
		std::uint32_t slot;
		ShadowCasters casters{ ShadowCasters::All };
		ShadowSource source{ ShadowSource::Sun };
		// A point light's camera-relative position and radius (what lies outside cannot shadow it).
		glm::vec4 light{ 0.0f };
	};

	// What a layer says about its shadow casters after prepare (SceneLayer::shadow_changes).
	struct ShadowChanges
	{
		// It has moving casters this frame (drawn in ShadowCasters::Moving passes).
		bool moving{ false };
		// Its still casters differ from last frame's (added, removed or moved): the kept maps are redrawn.
		bool stillChanged{ false };
		// It has casters that colour the light through them (drawn in draw_shadow_tint).
		bool tinted{ false };
	};

	// What a layer gets each frame, once for each view drawn (the main view, then each visible inset).
	struct SceneFrame
	{
		// 0 for the main view, an inset's id for an inset. Layers that keep per-frame GPU data (written with
		// Queue::WriteBuffer, which lands before any of the frame's passes run) keep one set per view.
		std::uint32_t view;
		// The view's camera, with this frame's jitter (temporal anti-aliasing) in its projection.
		const Camera3D& camera;
		glm::mat4 viewProjection;
		std::uint32_t width, height;
		// Group 0 of every scene pipeline: the frame uniforms (struct Frame in scene_common.wgsl).
		const wgpu::BindGroup& frameGroup;
		// Group 0 in shadow passes (SceneRenderer::shadow_frame_layout): the frame uniforms without the shadow map, which
		// is being drawn. Compute pipelines use it too.
		const wgpu::BindGroup& shadowFrameGroup;
		// Group 2 of translucent pipelines (SceneRenderer::scene_inputs_layout): the opaque scene's colour and depth,
		// and the clouds over it.
		const wgpu::BindGroup& sceneInputsGroup;
		// Where this view's camera was last frame (for motion vectors): its position now if there was no last frame.
		glm::dvec3 previousCameraPosition;
		double time;
		// Times a pass of a layer's own under a name (for wgpu's timestampWrites); may be empty.
		const std::function<const wgpu::PassTimestampWrites*(const char*)>& passTiming;
		const wgpu::PassTimestampWrites* timing(const char* category) const { return passTiming ? passTiming(category) : nullptr; }
	};

	class SceneLayer
	{
	public:
		virtual ~SceneLayer() = default;
		// Before the scene pass: uploads and compute work.
		virtual void prepare(wgpu::CommandEncoder&, const SceneFrame&) {}
		// In each shadow cascade's depth-only pass (shadow_format, Less): what casts shadows, of the kind the cascade asks
		// for (ShadowCasters): a layer draws its still casters for Still, its moving ones for Moving, and both for All.
		virtual void draw_shadow(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) {}
		// After prepare: whether it has moving casters, and whether its still ones changed since last frame.
		virtual ShadowChanges shadow_changes(const SceneFrame&) const { return {}; }
		// Whether any of its moving casters may lie within a camera-relative sphere (a point light's reach). Saying so when
		// unsure is safe; saying not when one does leaves its shadow out of that light's.
		virtual bool moving_casters_near(const SceneFrame&, const glm::vec3& /*centre*/, float /*radius*/) const { return false; }
		// When its still casters changed (shadow_changes), whether the change may lie within a camera-relative sphere: a
		// point light whose sphere it misses keeps its kept maps. By default, any change might.
		virtual bool still_changed_near(const SceneFrame& frame, const glm::vec3& /*centre*/, float /*radius*/) const
		{
			return shadow_changes(frame).stillChanged;
		}
		// The same for a shadow cascade: whether the change may lie within the box a camera-relative view-projection sees
		// (its clip volume). A cascade it misses keeps its kept map. By default, any change might.
		virtual bool still_changed_in(const SceneFrame& frame, const glm::mat4& /*viewProjection*/) const
		{
			return shadow_changes(frame).stillChanged;
		}
		// In each cascade's tint pass (SceneRenderer::shadow_tint_format, no depth, SceneRenderer::shadow_tint_blend(),
		// ShadowCasters::All), when a layer's shadow_changes() says `tinted`: what colours the sun's light through it
		// (coloured glass). The fragment returns the light let through (rgb, multiplied into the map's) and its depth in
		// the cascade (alpha, the least kept): what lies beyond that depth from the sun is lit in the product's colour.
		virtual void draw_shadow_tint(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) {}
		// Whether the layer has a depth pre-pass this frame (asked after prepare). If any has, a pass with depth alone
		// (depth_format, cleared, Greater) comes before the opaque pass, which then goes on from its depth.
		virtual bool has_depth(const SceneFrame&) const { return false; }
		// In that pass.
		virtual void draw_depth(wgpu::RenderPassEncoder&, const SceneFrame&) {}
		// After it, before the opaque pass: compute work with the depth drawn (finding what it hides).
		virtual void after_depth(wgpu::CommandEncoder&, const SceneFrame&, const wgpu::TextureView& /*depth*/) {}
		// In the opaque pass: geometry writing depth and SceneRenderer::opaque_targets() (struct SceneSurface).
		virtual void draw_opaque(wgpu::RenderPassEncoder&, const SceneFrame&) {}
		// In the translucent pass, after the opaque scene, its reflections and sky are drawn and copied: blended geometry
		// into hdr_format, depth tested against the opaque depth (read only), which it may also sample (group 2).
		virtual void draw_translucent(wgpu::RenderPassEncoder&, const SceneFrame&) {}
		// After every view of the frame is drawn.
		virtual void end_frame() {}
		// A view (an inset) is gone: drop anything kept for it.
		virtual void forget_view(std::uint32_t) {}
	};

	// A picture in picture: the same scene from another camera, rendered at its own size and drawn over the frame in a
	// rectangle (after the main view, before the interface). Insets cost a scene render each (and a shadow map of their
	// own when they have shadows), so keep them small.
	struct SceneInset
	{
		Camera3D camera{};
		// Where it goes in the frame, in pixels from the top left. It may hang off the edges (that part is cut off);
		// nothing is drawn while either size is 0.
		std::int32_t x{}, y{};
		std::uint32_t width{}, height{};
		bool visible{ true };
		// Sun shadows (from a smaller shadow map than the main view's).
		bool shadows{ true };
	};
	using SceneInsetId = std::uint32_t;

	// A screen effect's values (see SceneRenderer::set_screen_effect).
	struct SceneScreenEffect
	{
		// 0..1, for fading the effect in and out; the effect is skipped at 0.
		float strength{ 1.0f };
		// The effect's own values, as `effect.params` in its shader.
		std::array<glm::vec4, 4> params{};
	};

	class SceneRenderer
	{
	public:
		static constexpr wgpu::TextureFormat hdr_format{ wgpu::TextureFormat::RG11B10Ufloat };
		// Anti-aliasing's history: blended a little at a time into itself, hdr_format's few bits would drift in hue.
		static constexpr wgpu::TextureFormat history_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr wgpu::TextureFormat cloud_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr wgpu::TextureFormat surface_format{ wgpu::TextureFormat::RGBA8Unorm };
		static constexpr wgpu::TextureFormat motion_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr wgpu::TextureFormat depth_format{ wgpu::TextureFormat::Depth32Float };
		static constexpr wgpu::TextureFormat shadow_format{ wgpu::TextureFormat::Depth16Unorm };
		// The sun's colour through translucent casters, per cascade (newer sun direction only), at 1/shadow_tint_divisor of
		// the shadow map's size: rgb the light let through, alpha the nearest such caster's depth.
		static constexpr wgpu::TextureFormat shadow_tint_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr std::uint32_t shadow_tint_divisor{ 2 };
		static wgpu::BlendState shadow_tint_blend() noexcept;
		static constexpr std::uint32_t shadow_cascades{ 3 };
		// Shadow maps per view: each cascade towards the newer sun direction, then each towards the older.
		static constexpr std::uint32_t shadow_slots{ shadow_cascades * 2 };
		// Shadows are cast from directions this far apart (radians), blending from one to the next as the sun moves. A map
		// redrawn at a slightly different angle every frame has its edges step from texel to texel, which pulses.
		static constexpr double shadow_sun_step{ 0.0087 };
		// Keep in step with cloud_shadow_texels in scene_common.wgsl. Each texel: r density (base times density), g density,
		// b darkness, a how far up the deck the clouds there reach.
		static constexpr std::uint32_t cloud_shadow_texels{ 1024 };
		static constexpr wgpu::TextureFormat cloud_shadow_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr std::uint32_t shadow_resolution{ 2048 };
		static constexpr std::uint32_t inset_shadow_resolution{ 1024 };
		static constexpr std::uint32_t max_point_lights{ 64 };
		// Point lights with shadows: a cube of maps each (6 layers of point_shadow_resolution), drawn after the sun's slots.
		static constexpr std::uint32_t max_shadowed_point_lights{ 32 };
		static constexpr std::uint32_t default_shadowed_point_lights{ 8 };
		static constexpr std::uint32_t point_shadow_resolution{ 256 };
		static constexpr std::uint32_t point_shadow_layers{ max_shadowed_point_lights * 6 };
		// Every shadow map a layer may be asked to draw (ShadowCascade::slot is below this).
		static constexpr std::uint32_t max_shadow_slots{ shadow_slots + point_shadow_layers };

		bool init(const wgpu::Device&, const wgpu::Queue&);
		void shutdown();
		bool ready() const noexcept { return m_device != nullptr; }

		void add_layer(SceneLayer*);
		void remove_layer(SceneLayer*);

		Camera3D& camera() noexcept { return m_camera; }
		const Camera3D& camera() const noexcept { return m_camera; }
		SceneEnvironment& environment() noexcept { return m_environment; }
		const SceneEnvironment& environment() const noexcept { return m_environment; }
		// Weather over the clouds that differs from place to place (see CloudWeatherMap); a map without
		// CloudWeatherMap::texels squared values clears it, so the environment's weather holds everywhere.
		void set_cloud_weather(const CloudWeatherMap&);
		bool has_cloud_weather() const noexcept { return m_cloudWeatherActive; }
		// What stops precipitation round the camera (see PrecipitationCover); a cover without PrecipitationCover::texels
		// squared heights clears it.
		void set_precipitation_cover(const PrecipitationCover&);
		// Rain or snow from place to place (see PrecipitationSnowMap); a map without PrecipitationSnowMap::texels squared
		// values clears it.
		void set_precipitation_snow(const PrecipitationSnowMap&);
		bool has_precipitation_snow() const noexcept { return m_precipSnowActive; }
		// This frame's point lights (the nearest max_point_lights to each view are used); the caller refills them.
		std::vector<ScenePointLight>& point_lights() noexcept { return m_pointLights; }
		// How many of the nearest shadow-casting point lights get shadow cubemaps (0..max_shadowed_point_lights).
		void set_point_shadow_slots(std::uint32_t count) noexcept { m_pointShadowSlots = std::min(count, max_shadowed_point_lights); }
		std::uint32_t point_shadow_slots() const noexcept { return m_pointShadowSlots; }
		// Voxel-traced indirect lighting volume around the camera (off by default).
		IndirectLight& indirect_light() noexcept { return m_indirect; }
		const IndirectLight& indirect_light() const noexcept { return m_indirect; }

		// For layers: the frame group's layout, and WGSL to put before their own source (struct Frame, its binding at
		// group 0, struct SceneSurface, fog and lighting helpers).
		const wgpu::BindGroupLayout& frame_layout() const noexcept { return m_frameLayout; }
		// Group 0 for shadow-pass and compute pipelines: binding 0 (the frame uniforms), and 11 and 12 (the cloud weather
		// map and its sampler).
		const wgpu::BindGroupLayout& shadow_frame_layout() const noexcept { return m_shadowFrameLayout; }
		// Group 2 for translucent pipelines: the opaque scene's colour, its depth and a linear sampler.
		const wgpu::BindGroupLayout& scene_inputs_layout() const noexcept { return m_sceneInputsLayout; }
		static std::string_view common_shader_source() noexcept;
		// WGSL declaring group 2 (sceneColour, sceneDepth, sceneSampler) and reading it (screen_of, scene_position,
		// scene_colour, trace_reflection); put after common_shader_source() in translucent shaders.
		static std::string_view scene_inputs_shader_source() noexcept;
		// The colour targets opaque pipelines write (struct SceneSurface's locations), none blended.
		static std::array<wgpu::ColorTargetState, 3> opaque_targets() noexcept;
		const wgpu::Device& device() const noexcept { return m_device; }
		const wgpu::Queue& queue() const noexcept { return m_queue; }

		// Renders the scene and writes it, tone mapped, into `target`, which it covers completely. `timing`, if given,
		// is asked for each pass's timestamp writes (by category) just before the pass begins.
		using PassTiming = std::function<const wgpu::PassTimestampWrites*(const char* category)>;
		void encode(wgpu::CommandEncoder&, const wgpu::TextureView& target, wgpu::TextureFormat targetFormat,
			std::uint32_t targetSamples, std::uint32_t width, std::uint32_t height, double time, const PassTiming& timing = {});
		void encode(const WindowSceneUnderlayEvent&, double time);

		// The HDR colour of the last frame before anti-aliasing and tone mapping (for tests and debugging).
		const wgpu::Texture& hdr_texture() const noexcept { return m_main.hdr; }

		// Insets (picture in picture); ids start at 1 and are not reused. inset() is null for an unknown id.
		SceneInsetId add_inset();
		void remove_inset(SceneInsetId);
		SceneInset* inset(SceneInsetId) noexcept;
		std::size_t inset_count() const noexcept { return m_insets.size(); }

		// A screen effect: a full-frame shader between the tone-mapped scene (with its insets) and the interface, which
		// reads the frame and may move, tint or mark it. `source` is WGSL defining
		// `fn screen_effect(pixel: vec2f, uv: vec2f) -> vec3f` (linear colour), which may call `frame_colour(uv)` and read
		// `effect` (struct ScreenEffect in scene_screen_effect.wgsl). An empty source removes the effect. Shader errors are
		// reported by the device, like any other shader's.
		void set_screen_effect(std::string_view source);
		bool has_screen_effect() const noexcept { return m_effectShader != nullptr; }
		SceneScreenEffect& screen_effect() noexcept { return m_screenEffect; }
		const SceneScreenEffect& screen_effect() const noexcept { return m_screenEffect; }

	private:
		// The images a view's post-processing may start from: the scene's HDR colour, or either history image.
		static constexpr std::size_t s_sources{ 3 };
		// What one view renders with: its uniforms, shadow map, targets and the state carried between its frames.
		struct ViewTargets
		{
			gpu::TrackedBuffer frameBuffer{}, pointLightBuffer{};
			wgpu::BindGroup frameGroup{}, shadowFrameGroup{};
			gpu::TrackedTexture shadowMap{};
			std::vector<wgpu::TextureView> shadowLayers{};
			// The still casters' maps, kept between frames: each frame a slot's is copied into shadowMap and the moving
			// casters drawn over it. `movingDrawn`: the slot's map in shadowMap differs from the kept one (it has moving casters
			// in it, or the kept one was just copied from another slot).
			gpu::TrackedTexture stillShadowMap{};
			std::vector<wgpu::TextureView> stillShadowLayers{};
			std::array<bool, shadow_slots> movingDrawn{};
			gpu::TrackedTexture shadowTint{};
			wgpu::TextureView shadowTintView{};
			std::vector<wgpu::TextureView> shadowTintLayers{};
			// Shadowed point lights' cubes (6 layers each), sampled, and their still casters' kept copies; each face's
			// camera-relative view-projection (a storage buffer). Each slot remembers the light it was drawn for (world
			// position and radius), so a light that stays put keeps its maps.
			gpu::TrackedTexture pointShadowMap{}, pointStillMap{};
			wgpu::TextureView pointShadowView{};
			std::vector<wgpu::TextureView> pointShadowLayers{}, pointStillLayers{};
			gpu::TrackedBuffer pointShadowMatrices{};
			struct PointShadowSlot
			{
				glm::dvec3 position{};
				float radius{}, near{};
				bool valid{ false };
				bool movingDrawn{ false };
				std::uint32_t age{};
			};
			std::array<PointShadowSlot, max_shadowed_point_lights> pointSlots{};
			wgpu::TextureView shadowView{};
			std::uint32_t shadowResolution{};
			// The older direction's maps (slots shadow_cascades and up) are drawn once, not every frame: when the sun steps
			// they are copied from the newer direction's, which were last frame's. `older` are the matrices they were drawn
			// with; `last` the newer set's, drawn last frame (and `lastValid` that they were); `stepSeen` the sun step
			// this view has caught up with.
			std::array<glm::mat4, shadow_cascades> lastShadowMatrices{}, olderShadowMatrices{};
			bool lastShadowsValid{ false }, olderShadowsValid{ false };
			// Where the camera was for each set of matrices (they are relative to it).
			glm::dvec3 lastShadowCamera{}, olderShadowCamera{};
			std::uint64_t shadowStepSeen{};
			// What each cascade's kept map was last drawn with (its matrix, relative to where the camera then was, and its box
			// in the world), and how many frames ago: while its box holds (the camera has not moved a snapping step, the sun
			// has not stepped) and nothing still changed inside it, the map is kept, its matrix moved to the camera's place,
			// and redrawn only every few frames.
			std::array<glm::mat4, shadow_cascades> drawnShadowMatrices{};
			std::array<glm::dvec3, shadow_cascades> drawnShadowCamera{};
			std::array<glm::dvec4, shadow_cascades> drawnShadowBoxes{};
			std::array<glm::vec3, shadow_cascades> drawnShadowSun{};
			std::array<std::uint32_t, shadow_cascades> shadowAge{};
			std::array<bool, shadow_cascades> shadowDrawn{};
			gpu::TrackedBuffer tonemapBuffer{}, taaBuffer{};
			gpu::TrackedBuffer histogram{}, exposure{}, exposureSettings{};

			// The clouds' density over a grid round the camera, for the shadows they cast (see scene_cloud_shadow.wgsl).
			gpu::TrackedTexture cloudShadow{};
			wgpu::TextureView cloudShadowView{};
			// How much sunlight gets through the clouds (fs_cloud_sun in scene_clouds.wgsl), and the frame group to draw it
			// with (without itself).
			gpu::TrackedTexture cloudSun{};
			wgpu::TextureView cloudSunView{};
			wgpu::BindGroup cloudSunFrameGroup{};
			// How much cloud is on the way to the sun from places in the clouds (cs_cloud_sun_depth), refreshed a few cells a
			// frame, or all at once when the last frame's says little (`cloudSunDepthSun`, the sun then; zero for never drawn).
			gpu::TrackedTexture cloudSunDepth{};
			wgpu::TextureView cloudSunDepthView{};
			wgpu::BindGroup cloudSunDepthGroup{};
			glm::vec3 cloudSunDepthSun{ 0.0f };
			gpu::TrackedTexture hdr{}, depth{}, surface{}, motion{}, sceneColour{};
			wgpu::TextureView hdrView{}, depthView{}, surfaceView{}, motionView{}, sceneColourView{};
			// The clouds and light shafts are drawn at half size, then upsampled over the scene.
			// The clouds are accumulated over frames: drawn into cloudImage, blended with the last result in cloudHistory
			// (the pair swaps each frame; cloudHistoryIndex is the one written) and upsampled from there.
			gpu::TrackedTexture cloudImage{}, cloudImageDepth{}, shaftImage{};
			wgpu::TextureView cloudImageView{}, cloudImageDepthView{}, shaftImageView{};
			// The clouds alone at full size, for what is drawn after them but may lie behind them (scene_inputs.wgsl).
			gpu::TrackedTexture cloudLayer{};
			wgpu::TextureView cloudLayerView{};
			// Each history texel's scene depth is kept beside it, so a texel is only blended with history drawn at a
			// matching depth (not the geometry's next to it, which cuts the clouds short).
			std::array<gpu::TrackedTexture, 2> cloudHistory{}, cloudDepthHistory{};
			std::array<wgpu::TextureView, 2> cloudHistoryViews{}, cloudDepthHistoryViews{};
			std::array<wgpu::BindGroup, 2> cloudResolveGroups{}, cloudUpsampleGroups{};
			wgpu::BindGroup shaftUpsampleGroup{};
			std::uint32_t cloudHistoryIndex{};
			bool cloudHistoryValid{ false };
			std::array<gpu::TrackedTexture, 2> history{};
			std::array<wgpu::TextureView, 2> historyViews{};
			std::vector<gpu::TrackedTexture> bloom{};
			std::vector<wgpu::TextureView> bloomViews{};
			wgpu::BindGroup volumeGroup{}, cloudGroup{}, sceneInputsGroup{}, reflectGroup{};
			std::array<wgpu::BindGroup, 2> taaGroups{};
			std::vector<wgpu::BindGroup> bloomDownGroups{}, bloomUpGroups{};
			// Indexed by source (0 the HDR colour, 1 and 2 the history images).
			std::array<wgpu::BindGroup, s_sources> tonemapGroups{}, exposureGroups{}, bloomFirstGroups{};
			std::uint32_t width{}, height{}, divisor{};

			// Carried between frames.
			glm::mat4 previousViewProjection{ 1.0f };
			glm::dvec3 previousPosition{};
			bool hasPrevious{ false };
			// How many frames the camera has stayed where it is.
			std::uint32_t stillFrames{};
			bool historyValid{ false };
			std::uint32_t historyIndex{};
			std::uint64_t frameIndex{};
			double lastTime{};
			// Which source the post-processing of the last render_view ended on.
			std::size_t output{};
		};
		struct InsetSlot
		{
			SceneInsetId id;
			SceneInset settings;
			ViewTargets targets;
		};

		bool create_view(ViewTargets&, std::uint32_t shadowResolution, const char* label, bool withPointShadows = false);
		bool resize_view(ViewTargets&, std::uint32_t width, std::uint32_t height, std::uint32_t divisor);
		// Renders a view's scene into its HDR target and post-processes it (anti-aliasing, exposure, bloom).
		void render_view(wgpu::CommandEncoder&, ViewTargets&, std::uint32_t view, const Camera3D&, bool shadowsWanted, double time);
		void post_process(wgpu::CommandEncoder&, ViewTargets&, double delta);
		// Tone maps a view into `target`: all of it (cleared first), or into the rectangle at x, y (kept to the target).
		void tonemap_view(wgpu::CommandEncoder&, ViewTargets&, const wgpu::TextureView& target, wgpu::TextureFormat, std::uint32_t samples,
			std::uint32_t targetWidth, std::uint32_t targetHeight, bool whole, std::int32_t x, std::int32_t y);
		struct TonemapPipeline
		{
			wgpu::TextureFormat format;
			std::uint32_t samples;
			wgpu::RenderPipeline pipeline;
		};

		const wgpu::RenderPipeline& tonemap_pipeline(wgpu::TextureFormat, std::uint32_t samples);
		const wgpu::PassTimestampWrites* timing(const char* category) const;
		const wgpu::TextureView& source_view(const ViewTargets&, std::size_t source) const;

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		Camera3D m_camera{};
		SceneEnvironment m_environment{};
		// The two sun directions the shadows blend between, and how far across (1: all the newer).
		glm::dvec3 m_shadowSunFrom{}, m_shadowSunTo{};
		float m_shadowBlend{ 1.0f };
		// Counts the changes of the shadows' sun directions; whether the latest was a step to the next direction (not a leap).
		std::uint64_t m_shadowStep{};
		bool m_shadowStepSmooth{ false };
		void update_shadow_sun();
		std::vector<SceneLayer*> m_layers{};
		std::vector<ScenePointLight> m_pointLights{};
		std::uint32_t m_pointShadowSlots{ default_shadowed_point_lights };
		PassTiming m_timing{};

		wgpu::BindGroupLayout m_frameLayout{}, m_shadowFrameLayout{}, m_sceneInputsLayout{};
		wgpu::RenderPipeline m_skyPipeline{};
		// Volumetric clouds: a full-screen raymarch blended over the sky and depth-occluded by geometry.
		wgpu::RenderPipeline m_cloudPipeline{};
		wgpu::BindGroupLayout m_cloudLayout{};
		// Draws the clouds' sun map (keep in step with cloud_sun_texels in scene_common.wgsl).
		static constexpr std::uint32_t cloud_sun_texels{ 512 };
		wgpu::RenderPipeline m_cloudSunPipeline{};
		wgpu::BindGroupLayout m_cloudSunFrameLayout{};
		// Works out the clouds' sun depth (keep in step with cloud_sun_depth_cells and _turns in scene_clouds.wgsl).
		static constexpr std::uint32_t cloud_sun_depth_cells{ 256 }, cloud_sun_depth_layers{ 32 }, cloud_sun_depth_turns{ 16 };
		wgpu::ComputePipeline m_cloudSunDepthPipeline{};
		wgpu::BindGroupLayout m_cloudSunDepthLayout{};
		// The tiling 3D noise that sculpts them, baked once (scene_cloud_noise.wgsl).
		static constexpr std::uint32_t cloud_shape_texels{ 128 };
		static constexpr std::uint32_t cloud_detail_texels{ 64 };
		gpu::TrackedTexture m_cloudShapeNoise{}, m_cloudDetailNoise{};
		wgpu::TextureView m_cloudShapeNoiseView{}, m_cloudDetailNoiseView{};
		wgpu::Sampler m_cloudNoiseSampler{};
		void bake_cloud_noise();
		// 3D precipitation (rain/snow), 3D rain splashes and lightning bolts, depth-tested against the opaque scene.
		wgpu::RenderPipeline m_precipPipeline{}, m_splashPipeline{}, m_lightningPipeline{};
		// Light shafts: a full-screen pass over the scene's depth, adding scattered sunlight.
		wgpu::BindGroupLayout m_volumeLayout{};
		wgpu::RenderPipeline m_volumePipeline{};
		// Puts the half-size clouds (premultiplied) and light shafts (additive) over the scene.
		wgpu::BindGroupLayout m_upsampleLayout{}, m_cloudUpsampleLayout{};
		wgpu::RenderPipeline m_cloudUpsamplePipeline{}, m_shaftUpsamplePipeline{};
		// Blends the clouds with last frame's.
		// Draws the clouds' shadow map.
		wgpu::RenderPipeline m_cloudShadowPipeline{};
		wgpu::BindGroupLayout m_cloudResolveLayout{};
		wgpu::RenderPipeline m_cloudResolvePipeline{};
		// Screen-space reflections on opaque surfaces.
		wgpu::BindGroupLayout m_reflectLayout{};
		wgpu::RenderPipeline m_reflectPipeline{}, m_ssaoPipeline{};
		// Temporal anti-aliasing.
		wgpu::BindGroupLayout m_taaLayout{};
		wgpu::RenderPipeline m_taaPipeline{};
		// Bloom: downsampling (the first step with its own filter) and upsampling.
		wgpu::BindGroupLayout m_bloomLayout{};
		wgpu::RenderPipeline m_bloomFirstPipeline{}, m_bloomDownPipeline{}, m_bloomUpPipeline{};
		// Automatic exposure.
		wgpu::BindGroupLayout m_exposureLayout{};
		wgpu::ComputePipeline m_histogramPipeline{}, m_averagePipeline{};

		wgpu::BindGroupLayout m_tonemapLayout{};
		wgpu::PipelineLayout m_tonemapPipelineLayout{};
		wgpu::ShaderModule m_tonemapShader{};
		std::vector<TonemapPipeline> m_tonemapPipelines{};

		wgpu::Sampler m_shadowSampler{}, m_linearSampler{};
		// The cloud weather map (CloudWeatherMap), in every view's frame group.
		gpu::TrackedTexture m_cloudWeather{};
		wgpu::TextureView m_cloudWeatherView{};
		glm::dvec2 m_cloudWeatherOrigin{};
		double m_cloudWeatherCell{ 1.0 };
		bool m_cloudWeatherActive{ false };
		// The precipitation cover (PrecipitationCover), in every view's frame group.
		gpu::TrackedTexture m_precipCover{};
		wgpu::TextureView m_precipCoverView{};
		glm::ivec2 m_precipCoverOrigin{};
		bool m_precipCoverActive{ false };
		// The snow map (PrecipitationSnowMap), in every view's frame group.
		gpu::TrackedTexture m_precipSnow{};
		wgpu::TextureView m_precipSnowView{};
		glm::dvec2 m_precipSnowOrigin{};
		double m_precipSnowCell{ 1.0 };
		bool m_precipSnowActive{ false };
		// `boxes`, when given, gets each cascade's box in the world: its snapped centre and radius (equal boxes cover the
		// same ground, wherever the camera is within them).
		std::array<glm::mat4, shadow_cascades> cascade_matrices(const Camera3D&, float aspect, const glm::vec3& sun, std::uint32_t resolution,
			glm::vec4& splits, glm::vec4& texels, std::array<glm::dvec4, shadow_cascades>* boxes = nullptr) const;

		// The screen effect: the frame is tone mapped into `m_effectImage` (as large as the target), which the effect's
		// pipeline (one per target format and sample count) draws into the target.
		static constexpr wgpu::TextureFormat s_effect_image_format{ wgpu::TextureFormat::RGBA8UnormSrgb };
		bool prepare_screen_effect(std::uint32_t width, std::uint32_t height);
		void draw_screen_effect(wgpu::CommandEncoder&, const wgpu::TextureView& target, wgpu::TextureFormat, std::uint32_t samples,
			double time);
		const wgpu::RenderPipeline& screen_effect_pipeline(wgpu::TextureFormat, std::uint32_t samples);
		SceneScreenEffect m_screenEffect{};
		wgpu::ShaderModule m_effectShader{};
		wgpu::BindGroupLayout m_effectLayout{};
		wgpu::PipelineLayout m_effectPipelineLayout{};
		std::vector<TonemapPipeline> m_effectPipelines{};
		gpu::TrackedBuffer m_effectBuffer{};
		gpu::TrackedTexture m_effectImage{};
		wgpu::TextureView m_effectImageView{};
		wgpu::BindGroup m_effectGroup{};
		std::uint32_t m_effectWidth{}, m_effectHeight{};

		ViewTargets m_main{};
		std::vector<InsetSlot> m_insets{};
		SceneInsetId m_nextInset{ 1 };
		IndirectLight m_indirect{};
	};
}
