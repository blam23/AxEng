#pragma once

// Renders a 3D scene into high dynamic range targets and tone maps it into the window's frame. Layers (such as the
// voxel renderer) draw into the scene's pass; the renderer adds the sky and distance fog and resolves exposure and
// tone mapping. Hook it to Window::get_scene_underlay_event_handler(). See docs/3d.md.

#include "axeng/core/render3d/camera3d.h"
#include "axeng/debug/gpu_memory.h"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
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
		// Scene colour is multiplied by 2^exposure (stops) before the curve.
		float exposure{ 0.0f };
		// The scene value that maps to white (Reinhard, Uncharted 2).
		float white{ 11.2f };
		float contrast{ 1.0f };
		float saturation{ 1.12f };
	};

	// Lighting and atmosphere for the frame. Colours are linear and may exceed 1 (radiance).
	struct SceneEnvironment
	{
		glm::vec3 sunDirection{ 0.3f, 0.8f, 0.5f };	// towards the sun; normalised by the renderer
		glm::vec3 sunColour{ 2.7f, 2.55f, 2.3f };
		glm::vec3 skyZenith{ 0.16f, 0.34f, 0.85f };
		glm::vec3 skyHorizon{ 0.55f, 0.7f, 0.92f };
		glm::vec3 groundColour{ 0.3f, 0.28f, 0.25f };
		// Light from the sky on surfaces, scaled by their ambient occlusion.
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
		TonemapSettings tonemap{};
	};

	// One cascade of the sun's shadow map: what a layer draws into it, camera-relative like the scene.
	struct ShadowCascade
	{
		glm::mat4 viewProjection;
		std::uint32_t index;
	};

	// What a layer gets each frame, once for each view drawn (the main view, then each visible inset).
	struct SceneFrame
	{
		// 0 for the main view, an inset's id for an inset. Layers that keep per-frame GPU data (written with
		// Queue::WriteBuffer, which lands before any of the frame's passes run) keep one set per view.
		std::uint32_t view;
		const Camera3D& camera;
		glm::mat4 viewProjection;
		std::uint32_t width, height;
		// Group 0 of every scene pipeline: the frame uniforms (struct Frame in scene_common.wgsl).
		const wgpu::BindGroup& frameGroup;
		// Group 0 in shadow passes (SceneRenderer::shadow_frame_layout): the frame uniforms without the shadow map, which
		// is being drawn.
		const wgpu::BindGroup& shadowFrameGroup;
		double time;
	};

	class SceneLayer
	{
	public:
		virtual ~SceneLayer() = default;
		// Before the scene pass: uploads and compute work.
		virtual void prepare(wgpu::CommandEncoder&, const SceneFrame&) {}
		// In each shadow cascade's depth-only pass (shadow_format, Less, cleared to 1): what casts shadows.
		virtual void draw_shadow(wgpu::RenderPassEncoder&, const SceneFrame&, const ShadowCascade&) {}
		// In the scene pass, before the sky: opaque geometry writing depth.
		virtual void draw_opaque(wgpu::RenderPassEncoder&, const SceneFrame&) {}
		// In the scene pass, after the sky: blended geometry, depth tested but not written.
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

	class SceneRenderer
	{
	public:
		static constexpr wgpu::TextureFormat hdr_format{ wgpu::TextureFormat::RGBA16Float };
		static constexpr wgpu::TextureFormat depth_format{ wgpu::TextureFormat::Depth32Float };
		static constexpr wgpu::TextureFormat shadow_format{ wgpu::TextureFormat::Depth32Float };
		static constexpr std::uint32_t shadow_cascades{ 3 };
		static constexpr std::uint32_t shadow_resolution{ 2048 };
		static constexpr std::uint32_t inset_shadow_resolution{ 1024 };

		bool init(const wgpu::Device&, const wgpu::Queue&);
		void shutdown();
		bool ready() const noexcept { return m_device != nullptr; }

		void add_layer(SceneLayer*);
		void remove_layer(SceneLayer*);

		Camera3D& camera() noexcept { return m_camera; }
		const Camera3D& camera() const noexcept { return m_camera; }
		SceneEnvironment& environment() noexcept { return m_environment; }
		const SceneEnvironment& environment() const noexcept { return m_environment; }

		// For layers: the frame group's layout, and WGSL to put before their own source (struct Frame, its binding at
		// group 0, fog and lighting helpers).
		const wgpu::BindGroupLayout& frame_layout() const noexcept { return m_frameLayout; }
		// Group 0 for shadow-pass pipelines: binding 0 (the frame uniforms) only.
		const wgpu::BindGroupLayout& shadow_frame_layout() const noexcept { return m_shadowFrameLayout; }
		static std::string_view common_shader_source() noexcept;
		const wgpu::Device& device() const noexcept { return m_device; }
		const wgpu::Queue& queue() const noexcept { return m_queue; }

		// Renders the scene and writes it, tone mapped, into `target`, which it covers completely.
		void encode(wgpu::CommandEncoder&, const wgpu::TextureView& target, wgpu::TextureFormat targetFormat,
			std::uint32_t targetSamples, std::uint32_t width, std::uint32_t height, double time,
			const wgpu::PassTimestampWrites* sceneTiming = nullptr, const wgpu::PassTimestampWrites* tonemapTiming = nullptr);
		void encode(const WindowSceneUnderlayEvent&, double time);

		// The HDR colour of the last frame (for tests and debugging).
		const wgpu::Texture& hdr_texture() const noexcept { return m_main.hdr; }

		// Insets (picture in picture); ids start at 1 and are not reused. inset() is null for an unknown id.
		SceneInsetId add_inset();
		void remove_inset(SceneInsetId);
		SceneInset* inset(SceneInsetId) noexcept;
		std::size_t inset_count() const noexcept { return m_insets.size(); }

	private:
		// What one view renders with: its uniforms, shadow map and targets.
		struct ViewTargets
		{
			gpu::TrackedBuffer frameBuffer{};
			wgpu::BindGroup frameGroup{}, shadowFrameGroup{};
			gpu::TrackedTexture shadowMap{};
			std::vector<wgpu::TextureView> shadowLayers{};
			wgpu::TextureView shadowView{};
			std::uint32_t shadowResolution{};
			gpu::TrackedBuffer tonemapBuffer{};
			wgpu::BindGroup tonemapGroup{}, volumeGroup{};
			gpu::TrackedTexture hdr{}, depth{};
			wgpu::TextureView hdrView{}, depthView{};
			std::uint32_t width{}, height{};
		};
		struct InsetSlot
		{
			SceneInsetId id;
			SceneInset settings;
			ViewTargets targets;
		};

		bool create_view(ViewTargets&, std::uint32_t shadowResolution, const char* label);
		bool resize_view(ViewTargets&, std::uint32_t width, std::uint32_t height);
		// Renders a view's scene into its HDR target.
		void render_view(wgpu::CommandEncoder&, ViewTargets&, std::uint32_t view, const Camera3D&, bool shadowsWanted, double time,
			const wgpu::PassTimestampWrites* sceneTiming);
		// Tone maps a view into `target`: all of it (cleared first), or into the rectangle at x, y (kept to the target).
		void tonemap_view(wgpu::CommandEncoder&, ViewTargets&, const wgpu::TextureView& target, wgpu::TextureFormat, std::uint32_t samples,
			std::uint32_t targetWidth, std::uint32_t targetHeight, bool whole, std::int32_t x, std::int32_t y,
			const wgpu::PassTimestampWrites* timing);
		struct TonemapPipeline
		{
			wgpu::TextureFormat format;
			std::uint32_t samples;
			wgpu::RenderPipeline pipeline;
		};

		const wgpu::RenderPipeline& tonemap_pipeline(wgpu::TextureFormat, std::uint32_t samples);

		wgpu::Device m_device{};
		wgpu::Queue m_queue{};
		Camera3D m_camera{};
		SceneEnvironment m_environment{};
		std::vector<SceneLayer*> m_layers{};

		wgpu::BindGroupLayout m_frameLayout{}, m_shadowFrameLayout{};
		wgpu::RenderPipeline m_skyPipeline{};
		// Light shafts: a full-screen pass over the scene's depth, adding scattered sunlight.
		wgpu::BindGroupLayout m_volumeLayout{};
		wgpu::RenderPipeline m_volumePipeline{};

		wgpu::BindGroupLayout m_tonemapLayout{};
		wgpu::PipelineLayout m_tonemapPipelineLayout{};
		wgpu::ShaderModule m_tonemapShader{};
		std::vector<TonemapPipeline> m_tonemapPipelines{};

		wgpu::Sampler m_shadowSampler{};
		std::array<glm::mat4, shadow_cascades> cascade_matrices(const Camera3D&, float aspect, const glm::vec3& sun, std::uint32_t resolution,
			glm::vec4& splits, glm::vec4& texels) const;

		ViewTargets m_main{};
		std::vector<InsetSlot> m_insets{};
		SceneInsetId m_nextInset{ 1 };
	};
}
