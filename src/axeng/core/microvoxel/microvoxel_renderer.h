#pragma once

#include "axeng/core/microvoxel/brick_volume.h"
#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ax::microvoxel
{
	struct Material
	{
		glm::vec3 colour{ 0.5f };	// linear
		float variation{ 0.06f };	// how much brightness varies from voxel to voxel
		glm::vec3 emission{};
		float gloss{};	// how much it mirrors what is round it, 0 to 1
		float ripple{};	// how much the top of it moves like water, 0 to 1: waves, foam at its edges, and what it mirrors
		// What something that ripples looks like where it is shallow, near its edge. Black for the same as `colour`.
		glm::vec3 shallows{};
		float metal{};	// 0 to 1: a part's voxels mirror in their own colour. Parts only, as `gloss` also gives them highlights.
		float pulse{};	// 0 to 1: how much `emission` swells and fades
		float pulseSpeed{ 1.0f };	// times a second
		float flow{};	// 0 to 1: slow viscous crust drifting over an emissive surface
	};

	// A small rigid model: up to 64 voxels a side, x fastest, then z, then y.
	struct PartModel
	{
		glm::ivec3 size{};
		std::vector<MaterialId> voxels{};
	};

	// A model placed in the world. `transform` takes the model's voxels to the volume's; its linear part must be a rotation,
	// with a scale along the model's own axes before it if wanted. A part keeps its light from frame to frame under its place in the list, so keep places stable, and change
	// `generation` when one is given to something else.
	struct Part
	{
		glm::mat4x3 transform{ 1.0f };
		std::uint32_t model{};
		std::uint8_t generation{};
		glm::u8vec3 tint{ 255 };
		float emission{ 1.0f };	// scales the materials' emission
		bool castsShadow{ true };	// false for things that are lights themselves
		// Parts of one figure share a group (up to 2^20 - 1; 0 for none), drawn in one of Settings::styles: lines go round the
		// group as a whole.
		std::uint32_t group{};
		std::uint8_t style{};
	};

	// An area painted on the volume's surfaces, over all lighting. See Renderer::marks.
	struct Mark
	{
		enum class Shape : std::uint32_t { Circle, Ring, Cone, Line };
		// Plain: an edge, a tint, and a stronger one as far as `fill` has got. Hatched: the same with stripes, to tell it from
		// others without colour. Glow: soft light with no edge. Dashed: a turning broken edge alone. Outline: an
		// unbroken one alone.
		enum class Pattern : std::uint32_t { Plain, Hatched, Glow, Dashed, Outline };
		glm::vec3 centre{};	// voxels; a line starts here
		float radius{ 10.0f };	// or the length of a line
		glm::vec2 way{ 0.0f, 1.0f };	// along x and z, of length one: cones and lines
		float width{};	// a ring's inner radius, a line's width, a cone's whole angle in radians
		float fill{};	// 0 to 1, outwards or along
		glm::vec3 colour{ 1.0f };	// as it should look, whatever the exposure
		float opacity{ 1.0f };
		Shape shape{};
		Pattern pattern{};
	};

	// How a group of parts stands out from what is behind it.
	struct Style
	{
		glm::vec3 outline{};	// as it should look, whatever the exposure
		float strength{};	// 0 for no line
		float lift{ 1.0f };	// brightens the light it gets
		float fill{};	// light of its own colour added, so it can be seen in the dark
	};

	// See Renderer::add_particles.
	struct Particle
	{
		glm::vec3 position{};	// voxels
		glm::vec3 velocity{};	// voxels a second
		float life{ 2.0f };	// seconds
		float side{ 1.0f };	// voxels
		MaterialId material{ 1 };
		float weight{ 1.0f };	// how much of the gravity it feels: 0 drifts, below 0 rises
		float drag{};	// how soon the air takes its speed, a second
	};

	struct PointLight
	{
		glm::vec3 position{};	// voxels
		float reach{ 100.0f };	// voxels; the light fades out by here
		glm::vec3 colour{ 1.0f };	// at a metre
		float radius{ 2.0f };	// voxels, for the softness of its shadows
	};

	// A pressure wave: a ball that bends the picture at its edge and sends a ripple over anything that shines. See
	// Renderer::shocks.
	struct Shock
	{
		glm::vec3 centre{};	// voxels
		float radius{};	// voxels, for the caller to grow
		float width{ 24.0f };	// voxels
		float strength{ 1.0f };	// 0 to 1, for the caller to fade
	};

	// A ring ripple on glossy or water surfaces (no screen warp). See Renderer::wakes.
	struct Wake
	{
		glm::vec2 centre{};	// x, z in voxels
		float radius{};	// voxels, for the caller to grow
		float strength{ 1.0f };	// 0 to 1, for the caller to fade
	};

	struct View
	{
		glm::vec3 position{};	// voxels
		glm::vec3 forward{ 0.0f, -1.0f, 0.0f };
		float verticalFov{ 0.42f };	// radians
		glm::vec3 up{ 0.0f, 1.0f, 0.0f };	// anything else leans the picture
		// Parts block and bounce light for some way round this. Without it, round where the view meets the ground, which is no use
		// for one that looks along the ground or up.
		std::optional<glm::vec3> middle{};
	};

	enum class DebugView : std::uint32_t { None, Light, Colour, Faces, MissingFaces };

	struct Settings
	{
		float voxelsPerMetre{ 16.0f };
		glm::vec3 sunDirection{ -0.5f, 0.75f, 0.25f };	// towards the sun
		glm::vec3 sunColour{ 3.2f, 2.8f, 2.2f };
		float sunSoftness{ 0.015f };	// tangent of the sun's angular radius
		glm::vec3 skyTop{ 0.32f, 0.45f, 0.75f };
		glm::vec3 skyHorizon{ 0.55f, 0.6f, 0.7f };
		// What else there is in the sky, seen only in what mirrors it, 0 to 1.
		float clouds{}, stars{};
		float surfGlow{};	// how much the foam of what ripples shines by itself, in the colour of its shallows
		glm::vec2 current{};	// which way what ripples drifts, along x and z, in voxels a second
		glm::vec3 background{ 0.01f, 0.01f, 0.015f };
		// What stands between this point and the camera, within the radius, is left out of the picture but still casts its
		// shadow. In voxels; radius 0 for none.
		glm::vec3 cutCentre{};
		float cutRadius{};
		// More of the same, up to three: xyz centre, w radius.
		std::array<glm::vec4, 3> moreCuts{};
		// Boxes left out of the picture in the same way, wherever they are seen from: a roof lifted off, a wall lowered. In
		// voxels; the first that is empty ends them.
		struct Opening { glm::vec3 low{}, high{}; };
		std::array<Opening, 4> openings{};
		// Per-cell height cutaway mask: voxels in [origin, origin + size * cell) with y >= height are left out of primary
		// rays while still casting shadows. Width and depth up to 32 cells; 0 disables the mask.
		struct HeightMask
		{
			static constexpr int max_side{ 32 };
			glm::ivec2 origin{};
			int cell{ 24 };
			glm::ivec2 size{};
			std::array<std::uint16_t, max_side * max_side> heights{};
			// The heights are those at the middle of each cell, with a slope from one to the next, and nothing is cut beyond the outer
			// middles: a hole with rounded, sloping sides instead of steps. Give what is uncut a height well above everything, not
			// 0xffff, or the sides are upright. Fastest when the middles lie on multiples of 8 voxels.
			bool smooth{};
			// Smooth masks only. What is laid bare, by this or by any other cut, was buried, where there is no light: it is shown as a section instead, in its
			// own colours with layers, lit evenly by this much as seen (after exposure), from a tenth at `sectionLow` to all of it at
			// `sectionHigh`.
			glm::vec3 sectionLight{};
			float sectionLow{}, sectionHigh{ 1.0f };
			HeightMask() { heights.fill(0xffffu); }
			// From which height up a column is cut, or nothing if it is not.
			std::optional<float> cut_from(glm::vec2 column) const noexcept;
			bool cuts(glm::vec3 point) const noexcept { const auto from{ cut_from({ point.x, point.z }) }; return from && point.y >= *from; }
		};
		HeightMask heightMask{};
		float fogDensity{ 0.02f };	// a metre
		float fogFalloff{ 1.2f };	// metres
		float fogBase{};	// voxels
		float fogLight{ 0.35f };	// how much the lights show in it
		std::uint32_t lightRays{ 2 };	// 0 to 4 for each face
		float bounceHistory{ 64.0f }, sunHistory{ 6.0f }, lightHistory{ 8.0f };	// frames
		float bounceDistance{ 24.0f };	// metres
		float indirect{ 1.0f };	// scales bounced light where it is seen
		float wetness{};	// 0 to 1: darkens level ground, and fills its hollows with puddles that mirror
		float rain{};	// 0 to 1: drops falling on whatever shines. Apart from wetness, as the ground stays wet after it stops
		float frameSeconds{ 1.0f / 60.0f };	// how far particles move each frame
		float particleGravity{ 220.0f };	// voxels a second, each second
		bool temporalAntiAliasing{ true };
		// The picture is drawn at this fraction of the target's size in each direction (0.4 to 2), and scaled as it is tone mapped.
		float renderScale{ 1.0f };
		// Each face is lit and filtered once in this many frames (1 to 4). One that has just come into view is lit at once.
		std::uint32_t lightInterval{ 1 };
		// How many times as long a face of the volume waits whose light has settled: nothing sudden in the lights near it, no shadow's
		// edge on it, and enough gathered already. 1 for no longer than any other.
		std::uint32_t settledInterval{ 1 };
		std::uint32_t fogSteps{ 6 };	// along each ray, up to 6; 0 for no fog
		float exposure{ 1.0f }, bloom{ 0.06f }, contrast{ 1.05f }, saturation{ 1.05f };
		float vignette{};	// darkens the corners, 0 to 1
		glm::vec3 shadowTint{ 1.0f };	// split-tone multiplier for darker areas
		glm::vec3 highlightTint{ 1.0f };	// split-tone multiplier for brighter areas
		// Shows the sky where nothing is seen, in place of `background`, for views that look past the edge of the volume or up.
		// Nothing of it is made before it is asked for.
		bool showSky{};
		// Clouds with sides and hollows in the sky that is shown, and in what mirrors it, in place of the pattern of `clouds` (which
		// still shades the ground). They cost a good deal, and are for pictures. Nothing of them is made before they are asked for.
		struct DeepClouds
		{
			float cover{};	// 0 to 1; 0 for none
			glm::vec2 at{};	// which part of the endless clouds is over the origin, in metres
			float base{ 240.0f }, depth{ 320.0f };	// metres: where their undersides are, and how tall they may be
		};
		DeepClouds deepClouds{};
		// Anti-aliasing follows a view that turns as well as one that moves. Nothing of it is made before it is asked for.
		bool viewTurns{};
		// For a picture of a scene and a view that stand still: each frame is averaged with all those before it, from when this was
		// turned on or the history last reset, in place of the usual anti-aliasing. Some hundreds make edges as smooth as they can
		// be. Nothing of it is made before it is asked for, and it is let go of afterwards.
		bool gather{};
		// Sharp at one distance, and softer the further anything is from there, as through the lens of a camera. While frames are
		// gathered each is drawn from another point of the lens, which is exact; otherwise it is made up from one picture. Nothing of
		// it is made before it is asked for.
		struct DepthOfField
		{
			float radius{};	// of the lens, in voxels: 0 for none
			float focus{ 200.0f };	// how far away it is sharp, along the view, in voxels
		};
		DepthOfField depthOfField{};
		float heatHaze{};	// 0 to 1: rising air shimmer above hot emissive surfaces
		// Sharp along a band across the picture and softer above and below it, so that everything looks small. All of these are
		// shares of the picture's height. No blur, no cost.
		struct TiltShift
		{
			float blur{};	// how far the softest is spread
			float middle{ 0.5f };	// of the band, from the top
			float band{ 0.25f };	// how much is sharp
			float falloff{ 0.35f };	// from there to the softest
			// 0 goes by the picture alone. 1 goes by where a thing stands on the ground at `fogBase`, so that something tall in the
			// band is sharp all the way up, and stands out from what is behind its top.
			float depth{ 1.0f };
		};
		TiltShift tiltShift{};
		// Part::style picks one; the first is for parts of no style and stays plain.
		std::array<Style, 16> styles{};
		DebugView debugView{ DebugView::None };
	};

	struct RendererStats
	{
		std::uint32_t parts{}, lights{}, uploadedBricks{}, particles{};
		std::uint64_t volumeBytes{};
	};

	// Path traces a brick volume and rigid voxel parts: light is gathered for each visible voxel face rather than each
	// pixel, and kept with the face. See docs/microvoxel.md. Everything is on the window thread.
	class Renderer
	{
	public:
		// `faceTableBits`: the table holds 2^bits faces; about four times those in view is comfortable.
		bool init(const wgpu::Device&, const wgpu::Queue&, std::uint32_t faceTableBits = 20);

		void set_material(MaterialId, const Material&);
		// Models are kept until removed or cleared. A removed one's number goes to a later model, so parts showing it must
		// change `generation`.
		std::uint32_t add_model(const PartModel&);
		void remove_model(std::uint32_t);
		std::size_t model_count() const noexcept { return m_modelHeaders.size() / 4 - m_freeModels.size(); }
		void clear_models();

		// Mirrors the volume from now on; it must outlive the renderer or the next call. Null for none.
		void set_volume(BrickVolume*);
		// Tells the lighting that the volume changed in a ball, so it settles again quickly there.
		void note_edit(glm::vec3 centre, float radius);

		// Throws loose voxels into the picture. They fall, bounce off the volume and vanish, on the GPU alone, so nothing can
		// ask where they went. Past max_particles the oldest go first.
		void add_particles(std::span<const Particle>);

		std::vector<Part>& parts() noexcept { return m_parts; }
		std::vector<PointLight>& lights() noexcept { return m_lights; }
		// Painted in order, the last on top. Past max_marks, or 23 over one 2 m square, the first are left out.
		std::vector<Mark>& marks() noexcept { return m_marks; }
		// Fill again every frame. Past max_shocks the first are left out.
		std::vector<Shock>& shocks() noexcept { return m_shocks; }
		// Fill again every frame. Past max_wakes the first are left out.
		std::vector<Wake>& wakes() noexcept { return m_wakes; }
		View& view() noexcept { return m_view; }
		Settings& settings() noexcept { return m_settings; }

		// Forgets last frame, for a cut to another place.
		void reset_history() noexcept { m_hasHistory = false; m_gathered = 0; }

		struct Target
		{
			wgpu::TextureView view{};
			wgpu::TextureFormat format{};
			std::uint32_t sampleCount{ 1 }, width{}, height{};
		};
		// Timestamp writes for a pass of a category (a string literal), or null: Window::frame_pass_timing fits.
		using PassTiming = std::function<const wgpu::PassTimestampWrites*(const char*)>;
		void encode(wgpu::CommandEncoder&, const Target&, const PassTiming& = {});

		// Asks how far away what is seen at a place in the picture is, along the view: 0 to 1 from its top left. The next frame that is
		// encoded finds out, and some frames later `measured` has it, once, in voxels. 1e4 or more where nothing is seen.
		void measure(glm::vec2 at) { m_measure.asked = at; }
		std::optional<float> measured();

		const RendererStats& stats() const noexcept { return m_stats; }
		static constexpr std::uint32_t max_parts{ 16384 };
		static constexpr std::uint32_t max_lights{ 1024 };
		static constexpr std::uint32_t max_marks{ 512 };
		static constexpr std::uint32_t max_shocks{ 8 };
		static constexpr std::uint32_t max_wakes{ 16 };
		static constexpr std::uint32_t max_models{ 4096 };
		static constexpr std::uint32_t max_particles{ 65536 };

	private:
		struct ComputePass
		{
			wgpu::ComputePipeline pipeline{};
			const char* timing{};
		};

		void upload_volume();
		void upload_models();
		void upload_particles();
		void upload_frame(const Target&);
		void upload_lights();
		void upload_marks();
		void resize(std::uint32_t width, std::uint32_t height);
		void create_scene_groups();
		void create_target_groups();
		void make_sky();
		void make_clouds();
		void make_turning();
		void make_gather();
		void make_lens();
		void make_measure();
		wgpu::RenderPipeline tonemap_pipeline(wgpu::TextureFormat, std::uint32_t samples);

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		std::uint32_t m_faceCapacity{};

		BrickVolume* m_volume{};
		bool m_volumeStale{};
		std::uint32_t m_brickCapacity{};
		int m_ceiling{};	// in voxels: nothing in the volume is higher
		std::vector<Part> m_parts{};
		std::vector<PointLight> m_lights{};
		std::vector<Mark> m_marks{};
		std::vector<Shock> m_shocks{};
		std::vector<Wake> m_wakes{};
		std::vector<float> m_cellLight{};	// what each cell of lights has been giving lately
		std::vector<std::uint32_t> m_markCellData{};
		float m_seconds{};
		std::array<glm::vec4, 1024> m_palette{};
		bool m_paletteStale{ true }, m_modelsStale{ true }, m_groupsStale{ true };
		std::vector<std::uint32_t> m_modelHeaders{}, m_modelData{};
		struct ModelRange
		{
			std::size_t offset{}, words{};
		};
		std::vector<ModelRange> m_modelRanges{}, m_freeRanges{}, m_modelUploads{};
		std::vector<std::uint32_t> m_freeModels{};
		std::size_t m_modelCapacity{};

		std::vector<Particle> m_newParticles{};
		std::uint32_t m_nextParticle{}, m_particleCount{};
		float m_particlesLeft{};	// seconds until the last one is gone
		View m_view{};
		Settings m_settings{};
		RendererStats m_stats{};

		struct Edit
		{
			glm::vec4 ball{};
			std::uint32_t until{};
		};
		std::vector<Edit> m_edits{};

		std::uint32_t m_frame{ 1000 };
		bool m_hasHistory{};
		struct Measure
		{
			std::optional<glm::vec2> asked{};
			bool encoded{};
			std::shared_ptr<std::atomic<int>> mapped{};	// 1 once it is, 2 if it cannot be
			ComputePass pass{};
			wgpu::BindGroupLayout layout{};
			gpu::TrackedBuffer where{}, out{}, back{};
		};
		Measure m_measure{};
		std::uint32_t m_gathered{};	// frames in the mean so far
		glm::vec3 m_previousCamera{};
		glm::vec2 m_previousTangents{};
		std::optional<std::array<glm::vec4, 3>> m_previousAxes{};	// forward, right and up; only kept while the view turns
		std::uint32_t m_width{}, m_height{}, m_partCount{};
		std::uint32_t m_flip{};

		gpu::TrackedBuffer m_frameBuffer, m_paletteBuffer, m_gridBuffer, m_occupancyBuffer, m_materialBuffer, m_modelBuffer;
		std::array<gpu::TrackedBuffer, 2> m_partBuffers;
		gpu::TrackedBuffer m_moverBuffer, m_lightBuffer, m_lightCellBuffer, m_markBuffer, m_markCellBuffer, m_checkBuffer, m_keyBuffer, m_faceBuffer, m_smoothBuffer, m_shadeBuffer, m_visibleBuffer, m_indirectBuffer;
		gpu::TrackedBuffer m_tonemapBuffer, m_exposureBuffer, m_particleBuffer, m_particleStepBuffer, m_axesBuffer, m_cloudBuffer, m_gatherBuffer;

		gpu::TrackedTexture m_partKeys, m_partDepth, m_tileStyled, m_seenKeys, m_seenDistance, m_fog, m_colour, m_tilted, m_cloudShape, m_cloudDetail;
		bool m_canTilt{};	// whether m_tilted is there: it is only made once it is wanted
		std::array<gpu::TrackedTexture, 2> m_history;
		std::array<gpu::TrackedTexture, 2> m_sums;	// only there while frames are gathered
		std::vector<gpu::TrackedTexture> m_bloom;
		wgpu::Sampler m_sampler{};

		wgpu::BindGroupLayout m_sceneLayout{}, m_splatLayout{}, m_faceLayout{}, m_knownLayout{}, m_steadyLayout{}, m_postLayout{}, m_tonemapLayout{};
		wgpu::BindGroupLayout m_seeLayout{}, m_collectLayout{}, m_scatterLayout{}, m_composeLayout{}, m_particleMoveLayout{}, m_particleDrawLayout{}, m_warpLayout{}, m_tiltLayout{}, m_axesLayout{}, m_cloudLayout{}, m_gatherLayout{};
		std::array<wgpu::BindGroup, 2> m_sceneGroups{}, m_steadyGroups{}, m_warpGroups{}, m_gatherGroups{};
		std::array<wgpu::BindGroup, 3> m_tiltGroups{};
		wgpu::BindGroup m_tiltFillGroup{};
		wgpu::BindGroup m_splatGroup{}, m_faceGroup{}, m_knownGroup{}, m_seeGroup{}, m_collectGroup{}, m_scatterGroup{}, m_composeGroup{}, m_particleMoveGroup{}, m_particleDrawGroup{}, m_axesGroup{}, m_cloudGroup{};
		std::vector<wgpu::BindGroup> m_downGroups{}, m_upGroups{};
		std::array<wgpu::BindGroup, 3> m_tonemapGroups{};

		wgpu::RenderPipeline m_partPipeline{}, m_particlePipeline{}, m_bloomFirst{}, m_bloomDown{}, m_bloomUp{};
		ComputePass m_moveParticles{}, m_splat{}, m_see{}, m_seeCut{}, m_seeBoxCut{}, m_collect{}, m_sizeDispatch{}, m_light{}, m_filterNear{}, m_filterFar{}, m_scatter{}, m_compose{}, m_steady{}, m_warp{}, m_tilt{}, m_tiltFill{}, m_sky{}, m_cloudSky{}, m_cloudCompose{}, m_steadyTurning{}, m_gather{}, m_lens{}, m_lensFill{};
		wgpu::ShaderModule m_tonemapShader{};
		wgpu::PipelineLayout m_tonemapPipelineLayout{};
		struct TonemapPipeline
		{
			wgpu::TextureFormat format{};
			std::uint32_t samples{};
			wgpu::RenderPipeline pipeline{};
		};
		std::vector<TonemapPipeline> m_tonemapPipelines{};
		std::vector<std::uint32_t> m_lightCellData{};
		glm::uvec2 m_lightCells{};
	};
}
