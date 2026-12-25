#pragma once

#ifdef _WIN32
#include "axeng/debug/gpu_memory.h"
#include "axeng/core/windows_include.h"
#endif

// STD
#include <atomic>
#include <deque>
#include <filesystem>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <string_view>
#include <unordered_map>
#include <vector>

// GLFW
#ifndef __EMSCRIPTEN__
#include "axeng/external/glfw3webgpu.h"
#endif
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

// GFX
#include <webgpu/webgpu_cpp.h>
#include "axeng/core/webgpu_print.h"

// AxEng
#include "axeng/core/helpers.h"
#include "axeng/core/event.h"
#include "axeng/core/gpu_blob_cache.h"
#include "axeng/core/gpu_wait.h"
#include "axeng/debug/debug_view.h"
#include "axeng/core/camera.h"
#include "axeng/core/texture.h"
#include "axeng/core/retained_sprites.h"
#include "axeng/core/shapes/shape.h"
#include "axeng/core/lighting/light_renderer.h"
#include "axeng/core/materials/backdrop_blur.h"
#include "axeng/core/materials/material_renderer.h"
#include "axeng/core/particles/particle_system.h"
#include "axeng/core/window_events.h"

namespace ax
{
	bool setup_glfw();
	void teardown_glfw();

	struct WindowDefinition
	{
		uint32_t width{ 1920 };
		uint32_t height{ 1080 };
		std::string title{ "AxEng" };
		bool vsync{ true };
		bool resizable{ true };
		bool background{ false };	// shown without focus, behind other windows
		std::filesystem::path gpuCacheDirectory{};	// compiled shader cache, disabled when empty
	};

	struct WindowFrameImageEvent
	{
		bool success{ false };
		bool compared{ false };
		bool matches{ false };
		uint32_t differingPixels{ 0 };
		uint32_t pixelCount{ 0 };
		uint32_t maxChannelDifference{ 0 };
		std::string message{};
		std::string imageData{};
	};

	struct WindowLoopStatistics
	{
		double activeSeconds{}, discardedSeconds{};
		double updateMilliseconds{}, renderMilliseconds{};
		std::uint64_t updates{}, frames{}, catchUpTicks{}, renderedUpdate{}, failedFrames{};
	};

	class Window
	{
	public:
		DISABLE_COPY_AND_MOVE(Window);

		struct PendingDrawBatch
		{
			Texture* target{ nullptr };
			std::shared_ptr<Texture> targetLease{};
			ShapeList shapes;
			std::vector<SpriteDefinition> textures;
			// Draws the shapes' height instead of their colour (ShapeRenderer::draw_height); sprites are not drawn.
			bool height{ false };
			// Run on the window thread once the batch has been drawn, in order with the other batches: for work that
			// reads what earlier batches drew (a TextureFilter pass). A batch may have only this.
			std::function<void(const wgpu::Device&, const wgpu::Queue&)> after{};
		};

		Window(const WindowDefinition&);
		~Window();

		static void resize_event_handler(GLFWwindow* window, int width, int height);


		bool init_webgpu(wgpu::BackendType backendType = wgpu::BackendType::Undefined);
		bool init_imgui();
		void run_loop();
		// Zero retains the legacy variable-update loop. Normally configured before run_loop(); an update callback can
		// change the rate of a running loop, which restarts the loop's timing.
		void set_fixed_update_rate(double rate);
		// With fixed updates enabled, true renders every loop iteration (paced by VSync) instead of waiting for the
		// next fixed update, allowing smooth rendering at native display refresh rates.
		void set_uncapped_render(bool enabled) noexcept { m_uncappedRender = enabled; }
		bool uncapped_render() const noexcept { return m_uncappedRender; }
		// Fraction [0, 1] between the previous and next fixed update for presentation interpolation (1.0 when capped).
		double fixed_update_alpha() const noexcept { return m_fixedUpdateAlpha; }
		const WindowLoopStatistics& loop_statistics() const noexcept { return m_loopStatistics; }
		// Called on the window thread: `acquire` before the loop runs fixed updates (and the input events handled
		// between catch-up updates) or deferred functions, and `release` after them. The lock is free while the
		// window polls input between updates, renders and waits, so other threads can use what the update callbacks
		// guard. Callbacks that run at those times must take the lock themselves.
		// `release` is told whether a frame is about to be rendered, so an application can gather what that frame
		// draws while it still holds its lock.
		void set_application_lock(std::function<void()> acquire, std::function<void(bool rendering)> release);
		// True while the window is minimised and its updates are suspended. Safe to read from any thread.
		bool suspended() const noexcept { return m_suspended.load(std::memory_order_acquire); }

		void prevent_close();

		GLFWwindow* glfw_handle() const
		{
			return m_window;
		}

		using UpdateEventHandler = EventHandler<WindowUpdateEvent>;
		UpdateEventHandler& get_update_event_handler()
		{
			return m_updateEventHandler;
		}
		UpdateEventHandler& get_simulation_event_handler() { return m_simulationEventHandler; }
		UpdateEventHandler& get_post_update_event_handler() { return m_postUpdateEventHandler; }

		using PreRenderEventHandler = EventHandler<WindowPreRenderEvent>;
		PreRenderEventHandler& get_prepare_frame_event_handler() { return m_prepareFrameEventHandler; }
		PreRenderEventHandler& get_pre_render_event_handler()
		{
			return m_preRenderEventHandler;
		}

		using RenderEventHandler = EventHandler<WindowRenderEvent>;
		RenderEventHandler& get_render_event_handler()
		{
			return m_renderEventHandler;
		}
		// Fires after the scene pass has drawn its queued materials, while that pass is still open.
		RenderEventHandler& get_post_scene_render_event_handler()
		{
			return m_postSceneRenderEventHandler;
		}

		// Fires before the scene pass with the frame's encoder, for renderers with their own targets (see
		// WindowSceneUnderlayEvent and docs/3d.md).
		using SceneUnderlayEventHandler = EventHandler<WindowSceneUnderlayEvent>;
		SceneUnderlayEventHandler& get_scene_underlay_event_handler() { return m_sceneUnderlayEventHandler; }
		// Fires where the interface is drawn, before its shapes and text, for renderers that draw things in among them (see
		// WindowInterfaceEvent). Their depth is 0.5 + atan(z) / pi, compared with GreaterEqual.
		using InterfaceEventHandler = EventHandler<WindowInterfaceEvent>;
		InterfaceEventHandler& get_interface_event_handler() { return m_interfaceEventHandler; }
		// Timestamp writes for a pass timed with the frame's other passes (null without timestamp queries).
		const wgpu::PassTimestampWrites* frame_pass_timing(const char* category) { return m_frameTimer.pass(category); }

		// Fires in the pass that draws unlit world content after lighting has been applied (or, without lighting, at the
		// end of the scene pass). Draws here are not darkened by the light map: additive effects and emissive particles.
		// The pass has the surface format, sample_count() samples and depth_format() depth, like the scene pass.
		RenderEventHandler& get_post_unlit_render_event_handler()
		{
			return m_postUnlitRenderEventHandler;
		}

		// Draws a native module adds to the lighting passes, for content that only exists on the GPU (no sprites or
		// Light2D to submit). Each fires on the window thread with the pass open; see docs/lighting.md.
		using LightingDrawEventHandler = EventHandler<WindowLightingDrawEvent>;
		// Into the light map (light_map_format, 1 sample, no depth), with layer 0 lights: draw additively.
		LightingDrawEventHandler& get_light_map_draw_event_handler() { return m_lightMapDrawEventHandler; }
		// Into the radiance cascades' scene (radiance_scene_format, 1 sample, no depth): write albedo with alpha 1
		// where something blocks light. Only fires while radiance cascades run.
		LightingDrawEventHandler& get_radiance_occluder_draw_event_handler() { return m_radianceOccluderDrawEventHandler; }
		// Into the ambient occlusion masks (ao_mask_format, 1 sample, no depth): write coverage in red. Fires for slot 0
		// (casters, drawn with the shadow offset in the view) and slot 1 (silhouettes). Only while occlusion runs.
		LightingDrawEventHandler& get_ao_caster_draw_event_handler() { return m_aoCasterDrawEventHandler; }
		// Into the surface lighting pass (LightRenderer::SurfaceDraw: normal and emissive targets, 1 sample, their own
		// depth), after the lit sprites with surfaces. Fires only while LightingSettings::surfaces is enabled.
		LightingDrawEventHandler& get_surface_draw_event_handler() { return m_surfaceDrawEventHandler; }

		using UIEventHandler = EventHandler<WindowUIEvent>;
		UIEventHandler& get_ui_event_handler()
		{
			return m_uiEventHandler;
		}

		using RequestCloseEventHandler = EventHandler<WindowRequestCloseEvent>;
		RequestCloseEventHandler& get_request_close_event_handler()
		{
			return m_requestCloseEventHandler;
		}

		using ResizeEventHandler = EventHandler<WindowResizeEvent>;
		ResizeEventHandler& get_resize_event_handler()
		{
			return m_resizeEventHandler;
		}

		using FrameImageEventHandler = EventHandler<WindowFrameImageEvent>;
		FrameImageEventHandler& get_frame_image_event_handler()
		{
			return m_frameImageEventHandler;
		}

		bool capture_next_frame(const std::filesystem::path& path);
		bool compare_next_frame(Texture& reference, std::shared_ptr<Texture> referenceLease = {});

		wgpu::Device& device() noexcept { return m_device; }
		const wgpu::Device& device() const noexcept { return m_device; }
		wgpu::Queue& queue() noexcept { return m_queue; }
		const wgpu::Queue& queue() const noexcept { return m_queue; }
		wgpu::TextureFormat surface_format() const noexcept { return m_surfaceFormat; }
		wgpu::TextureFormat depth_format() const noexcept { return m_depthTextureFormat; }
		std::uint32_t sample_count() const noexcept { return m_sampleCount; }
		ParticleSystem& particle_system() noexcept { return m_particleSystem; }

		std::uint32_t width() const noexcept { return m_width; }
		std::uint32_t height() const noexcept { return m_height; }
		Camera& camera() noexcept { return m_camera; }
		const Camera& camera() const noexcept { return m_camera; }
		// Legacy naming: global is screen pixels; viewport is world coordinates.
		// Rectangles use (x, y, width, height).
		glm::vec2 global_to_viewport(const glm::vec2& position) const;
		glm::vec4 global_to_viewport(const glm::vec4& rect) const;
		glm::vec2 viewport_to_global(const glm::vec2& position) const;
		glm::vec4 viewport_to_global(const glm::vec4& rect) const;
		// Tests world-space overlap with the screen, including touching edges.
		bool screen_contains_region(const glm::vec4& rect) const;

		bool vsync() const noexcept { return m_vsync; }
		// Must call create_surfaces() after changing vsync
		void set_vsync(bool enabled) noexcept { m_vsync = enabled; }
		bool msaa_enabled() const noexcept { return m_sampleCount == 4; }
		void set_msaa_enabled(bool enabled);

		void set_clear_color(const wgpu::Color& color)
		{
			m_clearColor = color;
		}

		// Lit sprites and shapes are multiplied by the light map; unlit ones (sprite_flag_unlit, Shape::unlit and
		// everything in screen space) are drawn over the result.
		void set_lighting(const LightingSettings& settings);
		LightingSettings lighting() const;
		// Hands over the lights and glows for the next frame (they are used for one frame only) by swapping them
		// in, so the vectors come back empty with the capacity of a previous frame's.
		void submit_lights(std::vector<Light2D>& lights, std::vector<Glow2D>& glows);
		// As above, with occluders hiding the lights before them (see LightOccluder2D).
		void submit_lights(std::vector<Light2D>& lights, std::vector<Glow2D>& glows, std::vector<LightOccluder2D>& occluders);
		void submit_noise_shadow(std::optional<NoiseShadow2D> shadow);
		// Soft shadows for the next frame round the sprites with sprite_flag_ao_caster (none without one). Like the noise
		// shadow it keeps the lighting passes running by day.
		void submit_ambient_occlusion(std::optional<AmbientOcclusion2D> occlusion);
		// Round ambient occlusion stand-ins kept on the GPU: centre x, y and radius in world pixels each. Drawn into
		// this frame's shadow mask (submit_ao_discs) as sprite_flag_ao_only disc sprites are: swept from where each
		// stands out along the shadows' offset, with a silhouette three quarters of its size. Window thread only.
		struct AoDiscBatch
		{
			gpu::TrackedBuffer buffer;
			std::uint32_t count{};
		};
		std::shared_ptr<const AoDiscBatch> create_ao_disc_batch(std::span<const glm::vec3> discs);
		void submit_ao_discs(std::shared_ptr<const AoDiscBatch> batch);
		// Areas hiding the shadow casters beneath them for the next frame (AmbientOcclusionCut2D), swapped
		// in like submit_lights; the first max_ao_cuts count.
		void submit_ao_cuts(std::vector<AmbientOcclusionCut2D>& cuts);
		// Round occluders for the next frame's radiance cascades, swapped in like submit_lights. Sprites with
		// sprite_flag_occluder occlude too.
		void submit_radiance_circles(std::vector<RadianceCircle>& circles);
		// Mist for the next frame (none without one) and what stirs it, swapped in like submit_lights. Like the noise
		// shadow it keeps the lighting passes running by day.
		void submit_mist(std::optional<Mist2D> mist, std::vector<MistMover>& movers);
		// Where the mist forms first (MistMask); kept until replaced (null for none).
		void submit_mist_mask(std::shared_ptr<const MistMask> mask);
		// Queues a material draw for the next frame (see MaterialRenderer). World space draws land in the scene, or after
		// lighting for an unlit material; screen space draws land with the overlays. Thread safe.
		//
		// A frame with a screen space draw of a backdrop material gets an interface pass: everything else is drawn
		// first, lighting included, and copied and blurred for the backdrop, and then all screen space shapes, sprites
		// and materials are drawn over it with depth of their own, backdrop materials first.
		//
		// Each backdrop draw is a layer of the interface, from its lowest quad z (its floor) up to the next draw's
		// floor. With a layer limit above 1 (set_backdrop_layer_limit), the interface is drawn layer by layer from the
		// bottom: what lies below the lowest floor first, then for each layer a fresh copy and blur of everything drawn
		// so far, the layer's backdrop quads, and the screen space shapes, sprites and materials whose z lies in it.
		// So a backdrop draw shows the layers beneath it through itself. Past the limit, the lowest layers share one
		// copy.
		void submit_material_draw(MaterialDraw draw);
		// The most interface layers with a copy and blur of their own (see submit_material_draw), up to
		// max_backdrop_layers; 1 draws every backdrop draw over one copy of the frame, under the rest of the interface.
		void set_backdrop_layer_limit(std::uint32_t limit) noexcept;
		std::uint32_t backdrop_layer_limit() const noexcept { return m_backdropLayerLimit; }
		static constexpr std::uint32_t max_backdrop_layers{ 8 };
		// For the next frame: a screen space z below which everything is drawn before anything above it, whatever its
		// kind (translucent shapes are otherwise drawn before sprites, so a sprite at a lower z shows over them). No
		// copy or blur is made there. Up to max_interface_splits a frame; thread safe.
		void split_interface_at(float z);
		static constexpr std::size_t max_interface_splits{ 6 };
		// Whether the most recent frame ran the lighting passes, and what they drew.
		bool lighting_ran() const noexcept { return m_lightingRan; }
		LightRenderer::Stats lighting_stats() const noexcept { return m_lightRenderer.last_stats(); }
		// The GPU times of the latest frames' timed passes (GpuPassTimer), by category: the lighting's, the interface's
		// ("GPU ms: interface", "GPU ms: backdrop blur"), then the rest of the frame's (scene, transparency, overlay,
		// particles, gui and so on). Empty where the GPU cannot time passes.
		std::vector<GpuPassTimer::Timing> gpu_timings() const;
		// How many sprites the latest frame drew as shadow occluders (sprite_flag_occluder), 0 when no shadows ran.
		std::uint32_t occluder_sprites() const noexcept { return m_collectOccluders ? m_occluderSprites : 0u; }
		// How many sprites the latest frame drew as ambient occlusion casters (sprite_flag_ao_caster), 0 without it.
		std::uint32_t ao_caster_sprites() const noexcept { return m_collectAoCasters ? m_aoCasterSprites : 0u; }

		wgpu::BindGroup setup_bind_groups(const wgpu::TextureView& view);
		wgpu::BindGroup setup_bind_groups(const wgpu::TextureView& view, const wgpu::Buffer& buffer);
		void reload_pipeline();
		bool create_surfaces();

		SpriteDefinition* allocate_sprite();
		SpriteDefinition* allocate_group_sprite(const std::shared_ptr<SpriteGroup>& group);
		std::shared_ptr<SpriteGroup> create_sprite_group();
		void release_sprite_group(const std::shared_ptr<SpriteGroup>& group);
		void transfer_sprite(SpriteDefinition* sprite, const std::shared_ptr<SpriteGroup>& group);
		std::shared_ptr<StaticSpriteBatch> attach_sprite_batch(Texture* texture,
			std::shared_ptr<SpriteBuffer> data, glm::vec2 atlasOffset, std::int64_t order);
		void free_sprite(SpriteDefinition* sprite);
		std::size_t get_sprite_count() const;
		std::size_t sprite_allocations() const { return m_spriteAllocations; }
		std::size_t sprite_frees() const { return m_spriteFrees; }
		std::size_t static_uploads() const { return m_staticUploads; }
		std::size_t static_batch_count() const;
		double sprite_setup_deadline() const { return m_spriteSetupDeadline; }
		void invalidate_texture_bind_group(Texture* texture);

		bool submit_pending_draw_batch(PendingDrawBatch batch);
		// Snapshots queued sprites and debug shapes for execution after the active frame passes end.
		void draw_pending();

		void render_texture(Texture* tex, glm::vec2 position, std::shared_ptr<Texture> keepAlive = {});
		void render_texture(Texture* tex, glm::vec2 position, rectf region, std::shared_ptr<Texture> keepAlive = {});
		void render_texture(Texture* tex, glm::vec2 position, float r, rectf region, float z, glm::vec4 color, glm::vec2 scale, std::shared_ptr<Texture> keepAlive = {});
		void render_ui_texture(Texture* tex, glm::vec2 position, std::shared_ptr<Texture> keepAlive = {}, glm::vec4 clipRect = { 0.0f, 0.0f, -1.0f, -1.0f });
		void render_ui_texture(Texture* tex, glm::vec2 position, rectf region, std::shared_ptr<Texture> keepAlive = {}, glm::vec4 clipRect = { 0.0f, 0.0f, -1.0f, -1.0f });
		void render_ui_texture(Texture* tex, glm::vec2 position, float r, rectf region, float z, glm::vec4 color, glm::vec2 scale, std::shared_ptr<Texture> keepAlive = {}, glm::vec4 clipRect = { 0.0f, 0.0f, -1.0f, -1.0f });

		// Optional overloads that accept a z-index for depth ordering
		void render_texture(Texture* tex, glm::vec2 position, float z, std::shared_ptr<Texture> keepAlive = {});
		void render_texture(Texture* tex, glm::vec2 position, rectf region, float z, std::shared_ptr<Texture> keepAlive = {});
		void render_textures(std::vector<SpriteDefinition> sprites);
		// Queues one sprite for this frame exactly as given (flags such as sprite_flag_unlit included).
		void render_sprite(SpriteDefinition sprite);
		void render_ui_texture(Texture* tex, glm::vec2 position, float z, std::shared_ptr<Texture> keepAlive = {}, glm::vec4 clipRect = { 0.0f, 0.0f, -1.0f, -1.0f });
		void render_ui_texture(Texture* tex, glm::vec2 position, rectf region, float z, std::shared_ptr<Texture> keepAlive = {}, glm::vec4 clipRect = { 0.0f, 0.0f, -1.0f, -1.0f });

		void call_deferred(std::function<void()> func);
		// Drops every function still waiting to be called, releasing them on this thread (including any that releasing
		// them queues).
		void discard_deferred();

		// Embedding another process's window is only supported on Windows; elsewhere these do nothing.
		using ProcessId = std::uint32_t;
		bool try_embed_child(ProcessId processID);
		void try_kill_child(ProcessId processID);
		void set_embedded_child_position(ProcessId processID, int x, int y, int width, int height);
		void focus_child(ProcessId processID);
		void redirect_input_to_child(ProcessId processID);
		void reset_input_redirection();

	private:
		friend struct WindowTestAccess;

		struct FrameImageRequest;

		// Rendering
		// With splitUnlit, unlit sprites and shapes are held back to be drawn after lighting.
		void handle_render_pass(wgpu::RenderPassEncoder& pass, double delta, bool splitUnlit = false);
		// Which sprites a draw covers: everything (no lighting), or the lit or unlit share of a lit frame.
		enum class SpriteLayer : std::uint8_t { All, Lit, Unlit, ScreenSpace };
		// `viewport` replaces the view's bind group (group 1), such as one carrying a z window.
		void draw_sprite_batches(wgpu::RenderPassEncoder& pass, const wgpu::RenderPipeline& pipeline,
			const wgpu::RenderPipeline& sdfPipeline, SpriteLayer layer = SpriteLayer::All,
			const wgpu::BindGroup* viewport = nullptr);
		// One stretch of the interface's z, from `floor` up to the next one's; `blur` copies and blurs the frame first.
		struct InterfaceSegment
		{
			float floor{};
			bool blur{};
		};
		// The interface's stretches for this frame (see submit_material_draw): one for a single layer.
		std::vector<InterfaceSegment> interface_segments() const;
		// Draws the interface stretch by stretch.
		void encode_interface_layers(const std::vector<InterfaceSegment>& segments,
			const std::function<wgpu::RenderPassEncoder()>& beginPass, const std::function<void()>& blurBackdrop);
		void stage_sprite_batches();
		void draw_transparent_sprites(wgpu::RenderPassEncoder& pass, SpriteLayer layer = SpriteLayer::All);
		void draw_pending_batch(const PendingDrawBatch& batch, const wgpu::TextureView& screenView);
		wgpu::BindGroup get_texture_bind_group(Texture* texture);
		void render_gui(wgpu::RenderPassEncoder& pass, double delta);
		bool run_wgpu_render_pass(double delta, std::future<wgpu::SurfaceTexture> surfaceFuture);
		double m_fixedUpdateRate{};
		bool m_uncappedRender{};
		double m_fixedUpdateAlpha{ 1.0 };
		std::function<void()> m_acquireApplication{};
		std::function<void(bool)> m_releaseApplication{};
		std::atomic<bool> m_suspended{};
		double m_particleDeltaPending{};
		WindowLoopStatistics m_loopStatistics{};
		WindowFrameImageEvent read_frame_image
		(
			const FrameImageRequest& request,
			wgpu::Buffer& readback,
			uint32_t bytesPerRow
		);
		void ensure_uniform_capacity(uint32_t required);
		void ensure_sdf_uniform_capacity(uint32_t required);
		void create_composite_bind_group();
		wgpu::RenderPipeline setup_pending_pipeline(wgpu::TextureFormat format, bool distanceField, bool screenSpace);
		void queue_texture(SpriteDefinition sprite);

		// Logic
		void handle_tick(double delta, std::optional<double> frameDelta = {});

		// Properties
		uint32_t m_width;
		uint32_t m_height;
		bool m_vsync;
		std::uint32_t m_sampleCount{ 4 };
		std::uint32_t m_requestedSampleCount{ 4 };
		bool m_can_close{ true };
		Camera m_camera;

		// Events
		UpdateEventHandler m_updateEventHandler;
		UpdateEventHandler m_simulationEventHandler;
		UpdateEventHandler m_postUpdateEventHandler;
		PreRenderEventHandler m_preRenderEventHandler;
		PreRenderEventHandler m_prepareFrameEventHandler;
		RenderEventHandler m_renderEventHandler;
		RenderEventHandler m_postSceneRenderEventHandler;
		SceneUnderlayEventHandler m_sceneUnderlayEventHandler;
		InterfaceEventHandler m_interfaceEventHandler;
		void fire_interface_event(wgpu::RenderPassEncoder& pass, float low, float high);
		RenderEventHandler m_postUnlitRenderEventHandler;
		LightingDrawEventHandler m_lightMapDrawEventHandler;
		LightingDrawEventHandler m_radianceOccluderDrawEventHandler;
		LightingDrawEventHandler m_aoCasterDrawEventHandler;
		LightingDrawEventHandler m_surfaceDrawEventHandler;
		UIEventHandler m_uiEventHandler;
		RequestCloseEventHandler m_requestCloseEventHandler;
		ResizeEventHandler m_resizeEventHandler;
		FrameImageEventHandler m_frameImageEventHandler;

		// GLFW
		GLFWwindow* m_window{ nullptr };
		void register_window_events();
		static void window_close_handler(GLFWwindow* window);
#ifdef _WIN32
		static LRESULT CALLBACK raw_windows_event(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
			UINT_PTR subclassId, DWORD_PTR refData);
#endif

		// WGPU
		// Declared before the device, which uses it until it is destroyed.
		std::unique_ptr<GpuBlobCache> m_gpuCache;
		// The browser's device is only valid while the instance that made it exists.
		wgpu::Instance m_instance;
		wgpu::Adapter m_adapter;
		wgpu::Device m_device;
		wgpu::Queue m_queue;
		wgpu::Surface m_surface;
		wgpu::TextureFormat m_surfaceFormat{};
		bool m_surfaceSupportsCopySource{ false };
		wgpu::Color m_clearColor{ 0.0, 0.0, 0.0, 1.0 };
		gpu::TrackedTexture m_depthTexture;
		wgpu::TextureView m_depthTextureView;
		wgpu::TextureFormat m_depthTextureFormat{ wgpu::TextureFormat::Depth24Plus };
		gpu::TrackedTexture m_multisampleTexture;
		wgpu::ShaderModule m_shader;
		wgpu::ShaderModule m_sdfShader;
		wgpu::ShaderModule m_compositeShader;
		wgpu::RenderPipeline m_pipeline;
		wgpu::RenderPipeline m_screenSpacePipeline;
		wgpu::RenderPipeline m_oitPipeline;
		wgpu::RenderPipeline m_sdfPipeline;
		wgpu::RenderPipeline m_sdfScreenSpacePipeline;
		wgpu::RenderPipeline m_sdfOitPipeline;
		wgpu::RenderPipeline m_compositePipeline;
		gpu::TrackedTexture m_oitAccumulationTexture;
		wgpu::TextureView m_oitAccumulationView;
		gpu::TrackedTexture m_oitRevealageTexture;
		wgpu::TextureView m_oitRevealageView;
		wgpu::BindGroupLayout m_compositeGroupLayout;
		wgpu::BindGroup m_compositeBindGroup;
		gpu::TrackedBuffer m_uniforms;
		gpu::TrackedBuffer m_sdfUniforms;
		wgpu::Sampler m_nearestSampler;
		wgpu::Sampler m_linearSampler;
		wgpu::BindGroupLayout m_groupLayout;
		wgpu::BindGroupLayout m_globalLayout;
		gpu::TrackedBuffer m_viewportBuffer;
		wgpu::BindGroup m_viewportBindGroup;
		// Occluder sprites drawn into the radiance cascades' scene, with the grid's view.
		wgpu::RenderPipeline m_radianceOccluderPipeline;
		gpu::TrackedBuffer m_radianceViewportBuffer;
		wgpu::BindGroup m_radianceViewportBindGroup;
		// The ambient occlusion caster views (AmbientOcclusion::CasterDraw's slots), each with a camera buffer of its own.
		wgpu::RenderPipeline m_aoCasterPipeline;
		// Lit sprites' surfaces for the lighting's surface pass (basic_shader.wgsl's fs_surface), their textures' surface
		// textures in group 2.
		wgpu::RenderPipeline m_surfacePipeline;
		wgpu::BindGroupLayout m_surfaceTextureLayout;
		wgpu::BindGroup surface_bind_group(Texture* texture);
		std::array<gpu::TrackedBuffer, 4> m_aoViewportBuffers;
		std::array<wgpu::BindGroup, 4> m_aoViewportBindGroups;
		// The disc stand-ins (submit_ao_discs): their pipeline, and a camera (with the sweep) for each of their two slots.
		wgpu::RenderPipeline m_aoDiscPipeline;
		std::array<gpu::TrackedBuffer, 2> m_aoDiscViewBuffers;
		std::array<wgpu::BindGroup, 2> m_aoDiscViewBindGroups;
		// The frame's cuts (submit_ao_cuts) as the caster shaders read them: for the shifted shadows (slots 0 and 2), then
		// for where casters stand (1 and 3); the casters' group 2 binds them.
		wgpu::BindGroupLayout m_aoCutLayout;
		std::array<gpu::TrackedBuffer, 2> m_aoCutBuffers;
		std::array<wgpu::BindGroup, 2> m_aoCutBindGroups;
		std::vector<std::shared_ptr<const AoDiscBatch>> m_queuedAoDiscs;
		std::vector<std::shared_ptr<const AoDiscBatch>> m_frameAoDiscs;
		// Keyed by address, with the texture's serial: a texture freed without invalidating its entry may have its
		// address reused by a new one, which must not draw with the old texture's bind group.
		struct TextureBindGroup
		{
			uint64_t serial{};
			wgpu::BindGroup group{};
		};
		std::unordered_map<Texture*, TextureBindGroup> m_textureBindGroups;
		// By texture: its surface texture (Texture::surface), for the surface pipeline.
		std::unordered_map<Texture*, TextureBindGroup> m_surfaceBindGroups;
		std::mutex m_textureBindGroupsMutex{};
		std::map<std::tuple<wgpu::TextureFormat, bool, bool>, wgpu::RenderPipeline> m_pendingPipelines;

		std::vector<PendingDrawBatch> m_pendingDrawBatches;
		std::mutex m_pendingDrawMutex{};

		struct FrameImageRequest
		{
			Texture* reference{ nullptr };
			std::shared_ptr<Texture> referenceLease{};
			std::filesystem::path outputPath{};
		};
		std::mutex m_frameImageRequestMutex{};
		std::optional<FrameImageRequest> m_frameImageRequest{};

		struct SpriteGroupRange
		{
			Texture* tex;
			uint32_t start;
			uint32_t count;
			bool distanceField;
		};

		std::deque<SpriteDefinition> m_spriteSlots;
		std::vector<SpriteDefinition*> m_activeSprites;
		std::vector<SpriteDefinition*> m_freeSpriteSlots;
		std::vector<std::shared_ptr<SpriteGroup>> m_spriteVisibilityGroups;
		std::vector<std::shared_ptr<StaticSpriteBatch>> m_staticSpriteBatches;
		std::size_t m_spriteAllocations{};
		std::size_t m_spriteFrees{};
		std::size_t m_staticUploads{};
		double m_spriteSetupDeadline{};
		std::uint64_t m_spriteGeneration{};
		std::thread::id m_rendererThread{ std::this_thread::get_id() };
		std::mutex m_pendingTextureMutex{};
		std::vector<SpriteDefinition> m_queuedTextures;
		std::vector<SpriteDefinition> m_pendingTextures;
		std::unordered_map<Texture*, std::vector<const SpriteDefinition*>> m_spriteGroups;
		std::unordered_map<Texture*, std::vector<const SpriteDefinition*>> m_pendingSpriteGroups;
		std::vector<SpriteGpuData> m_spriteUploadData;
		std::vector<SdfSpriteGpuData> m_sdfUploadData;
		std::vector<const SpriteDefinition*> m_spriteUploadSources;
		std::vector<SpriteGroupRange> m_spriteGroupRanges;
		std::vector<SpriteGroupRange> m_unlitSpriteGroupRanges;
		std::vector<SpriteGroupRange> m_screenSpaceSpriteGroupRanges;
		// Lit sprites with sprite_flag_occluder, again, when radiance cascades run this frame.
		std::vector<SpriteGroupRange> m_occluderSpriteGroupRanges;
		std::vector<const SpriteDefinition*> m_occluderUploadScratch;
		// A hash of this frame's shadow occluder sprites (LightRenderer::encode's radianceOccluderSignature).
		std::uint64_t m_occluderSignature{};
		// How far (in world pixels) an occluder moves before the signature changes (radiance_still_step).
		float m_occluderStep{ 1.0f };
		std::uint32_t m_occluderSprites{};
		bool m_collectOccluders{};
		// Lit sprites with sprite_flag_ao_caster, again, when the frame has ambient occlusion: those drawn as themselves,
		// then the stand-ins (sprite_flag_ao_only).
		// The stand-ins' silhouettes (sprite_flag_ao_silhouette) come third.
		std::array<std::vector<SpriteGroupRange>, 3> m_aoSpriteGroupRanges;
		std::array<std::vector<const SpriteDefinition*>, 3> m_aoUploadScratch;
		std::uint32_t m_aoCasterSprites{};
		bool m_collectAoCasters{};
		UnlitShapeCapture m_unlitShapes;
		ShapeList m_unlitOverlayShapes;
		UnlitShapeCapture m_interfaceShapes;
		ShapeList m_interfaceOverlayShapes;
		BackdropBlur m_backdropBlur;
		GpuPassTimer m_interfaceTimer{ "GPU ms: interface total" };
		// Every other pass of the frame: the scene, transparency, overlays, particles and the gui.
		GpuPassTimer m_frameTimer{ "GPU ms: other passes total" };
		std::atomic<std::uint32_t> m_backdropLayerLimit{ 4 };
		std::vector<float> m_queuedInterfaceSplits, m_frameInterfaceSplits;
		// The view with a z window for each interface stretch (screen space sprites), and a draw for a stretch's share
		// of a material draw's quads.
		static constexpr std::size_t s_max_interface_segments{ max_backdrop_layers + max_interface_splits + 1 };
		std::array<gpu::TrackedBuffer, s_max_interface_segments> m_segmentViewportBuffers{};
		std::array<wgpu::BindGroup, s_max_interface_segments> m_segmentViewportBindGroups{};
		MaterialDraw m_segmentDraw{};
		// The world as drawn before refracting materials (water) go over it, for them to look through.
		BackdropBlur m_sceneCopy;
		bool m_interfaceActive{};
		std::vector<const SpriteDefinition*> m_litUploadScratch;
		std::vector<const SpriteDefinition*> m_unlitUploadScratch;
		std::vector<const SpriteDefinition*> m_screenSpaceUploadScratch;

		LightRenderer m_lightRenderer;
		mutable std::mutex m_lightingMutex{};
		std::mutex m_materialMutex{};
		std::vector<MaterialDraw> m_queuedMaterials, m_frameMaterials;
		LightingSettings m_lightingSettings{};
		std::vector<Light2D> m_queuedLights, m_frameLights;
		std::vector<Glow2D> m_queuedGlows, m_frameGlows;
		std::vector<LightOccluder2D> m_queuedOccluders, m_frameOccluders;
		std::vector<RadianceCircle> m_queuedRadianceCircles, m_frameRadianceCircles;
		std::vector<Light2D> m_mergedLights;
		std::optional<NoiseShadow2D> m_queuedNoiseShadow{};
		std::optional<AmbientOcclusion2D> m_queuedAmbientOcclusion{};
		std::vector<AmbientOcclusionCut2D> m_queuedAoCuts, m_frameAoCuts;
		std::optional<Mist2D> m_queuedMist{};
		std::vector<MistMover> m_queuedMistMovers{}, m_frameMistMovers{};
		std::shared_ptr<const MistMask> m_mistMask{};
		bool m_lightingRan{};
		size_t m_uniformStride{ SpriteGpuData::gpuDataSize };
		uint32_t m_uniformsCapacity{ 1024 };
		uint32_t m_sdfUniformsCapacity{ 1024 };

		std::mutex m_deferredMutex{};
		std::vector<std::function<void()>> m_deferred{};

#ifdef _WIN32
		std::map<ProcessId, HWND> m_childWindows{};
#endif
		ParticleSystem m_particleSystem;
	};
}
