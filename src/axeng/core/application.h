#pragma once

// stdlib
#include <atomic>
#include <filesystem>
#include <memory>
#include <queue>
#include <unordered_map>
#include <map>
#include <mutex>

// AxEng
#include "axeng/core/audio/audio_system.h"
#include "axeng/core/audio/audio_sample.h"
#include "axeng/core/audio/music.h"
#include "axeng/core/background_worker.h"
#include "axeng/core/native_tasks.h"
#include "axeng/core/custom_type.h"
#include "axeng/core/helpers.h"
#include "axeng/core/forward.h"
#include "axeng/core/font_sheet.h"
#include "axeng/core/sdf_font.h"
#include "axeng/core/log_timer.h"
#include "axeng/core/lua/bindings/lua_application_bindings.h"
#include "axeng/core/lua/bindings/lua_resource_bindings.h"
#include "axeng/core/lua/bindings/lua_shared_bindings.h"
#include "axeng/core/lua/bindings/lua_sprite_bindings.h"
#include "axeng/core/lua/bindings/lua_user_io_bindings.h"
#include "axeng/core/lua/lua_bindings.h"
#include "axeng/core/lua/lua_engine.h"
#include "axeng/core/resource_loader.h"
#include "axeng/core/lua/script.h"
#include "axeng/core/lua/shared.h"
#include "axeng/core/texture.h"
#include "axeng/core/user_files.h"
#include "axeng/core/window.h"
#include "axeng/core/native_application_module.h"

// GFX
#include <webgpu/webgpu_cpp.h>
#include "axeng/core/webgpu_print.h"

namespace ax
{
	namespace lua::bindings
	{
		struct LuaTextureLease;
	}

	class Application final
	{
	public:
		DISABLE_COPY_AND_MOVE(Application);

		static Application from_directory
		(
			flag_set<lua::Permission> permissions,
			std::string_view root,
			std::string_view sourceRoot = {},
			std::unique_ptr<NativeApplicationModule> nativeModule = {}
		);
		static Application from_embedded
		(
			flag_set<lua::Permission> permissions,
			EmbeddedResourceLayout&& layout,
			std::unique_ptr<NativeApplicationModule> nativeModule = {}
		);
		static Application from_zip
		(
			flag_set<lua::Permission> permissions,
			std::string_view zipFile,
			std::unique_ptr<NativeApplicationModule> nativeModule = {}
		);

		~Application();

		bool try_load(const std::vector<std::string>& args, wgpu::BackendType backendType);
		void cleanup();
		
		ResourceLoader& loader() noexcept { return m_loader; }
		const ResourceLoader& loader() const noexcept { return m_loader; }
		const std::filesystem::path& project_source_directory() const noexcept { return m_projectSourceDirectory; }

		bool has_window() const noexcept { return m_window != nullptr; }
		Window* window() noexcept { return m_window.get(); }
		const Window* window() const noexcept { return m_window.get(); }
		bool lua_debug_execution_enabled() const noexcept { return m_luaDebugExecutionEnabled; }
		void set_lua_debug_execution_enabled(bool enabled) noexcept { m_luaDebugExecutionEnabled = enabled; }

		const TextureManager& textures() const noexcept { return m_textures; }
		TextureManager& textures() noexcept { return m_textures; }

		const lua::ScriptManager& scripts() const noexcept { return m_scripts; }
		lua::ScriptManager& scripts() noexcept { return m_scripts; }

		const MusicManager& music() const noexcept { return m_music; }
		MusicManager& music() noexcept { return m_music; }

		const AudioSampleManager& audio_samples() const noexcept { return m_audioSamples; }
		AudioSampleManager& audio_samples() noexcept { return m_audioSamples; }

		// Null when audio is disabled (headless apps, or manifest.audio = false).
		audio::AudioSystem* audio() noexcept { return m_audio.get(); }
		const audio::AudioSystem* audio() const noexcept { return m_audio.get(); }

		const UserFileManager& user_files() const noexcept { return m_userFileManager; }
		UserFileManager& user_files() noexcept { return m_userFileManager; }

		const sol::environment& debug_get_env(Badge<debug::Debugger>) const noexcept { return m_env; }
		sol::environment& debug_get_env(Badge<debug::Debugger>) noexcept { return m_env; }

		using TempTextureList = std::map<std::string, std::shared_ptr<lua::bindings::LuaTextureLease>>;
		const TempTextureList& debug_get_temp_textures(Badge<debug::Debugger>) const noexcept { return m_tempTextures; }
		std::mutex& debug_get_temp_textures_mutex(Badge<debug::Debugger>) noexcept { return m_tempTexturesMutex; }

		void set_headless() noexcept { m_create_window = false; }
		void set_user_directory(std::filesystem::path user_directory) { m_userDirectory = std::move(user_directory); }
		// Show the window without taking focus and behind other windows (for unattended runs).
		void set_background_window(bool background) noexcept { m_backgroundWindow = background; }
		void set_audio_config(audio::AudioSystem::Config config) noexcept { m_audioConfig = config; }

		void call_deferred(std::function<void()>);
		// Like call_deferred, but returns false (and runs nothing) when there is no window or the app is shutting down.
		bool try_call_deferred(std::function<void()>);

		std::string safe_directory_name() const noexcept { return m_directory_name; }

		bool has_permission(lua::Permission p) const noexcept { return m_allowedPermissions[p]; }
		bool has_atlas_texture() const noexcept { return m_atlasTexture != nullptr; }

		using Predicate = lua::bindings::Predicate;
		using BindingCallback = lua::bindings::BindingCallback;
		using ConditionalBinding = lua::bindings::ConditionalBinding;
		void register_conditional_binding
		(
			const std::string& name,
			Predicate&& predicate,
			BindingCallback&& binding
		);

	private:
		friend void lua::bindings::setup_application_bindings(Application&, sol::state&, bool);
		friend void lua::bindings::setup_user_io_bindings(Application&, sol::state&, bool);
		friend void lua::bindings::setup_shared_bindings(Application&, sol::state&, bool);
		friend void lua::bindings::setup_resource_bindings(Application&, sol::state&);
		friend void lua::bindings::setup_sprite_bindings(Application&, sol::state&);

		Application
		(
			flag_set<lua::Permission> permissions,
			ResourceLoader&& loader,
			std::filesystem::path projectSourceDirectory = {},
			std::unique_ptr<NativeApplicationModule> nativeModule = {}
		);

		const std::vector<std::string> m_args;

		bool init_window(wgpu::BackendType backendType);
		void init_audio(const sol::table& manifest);
		void shutdown_audio();
		void add_manifest_bindings(sol::state&);
		ax::Error add_thread_bindings(sol::state&);
		std::unique_ptr<Window> m_window;
		std::unique_ptr<NativeApplicationModule> m_nativeModule;
		bool m_nativeModuleBound{ false };
		bool m_luaDebugExecutionEnabled{ true };

		ResourceLoader m_loader;
		std::filesystem::path m_projectSourceDirectory{};
		std::filesystem::path m_userDirectory{};
		bool m_backgroundWindow{ false };
		audio::AudioSystem::Config m_audioConfig{ audio::AudioSystem::default_config() };
		lua::ScriptManager m_scripts;
		TextureManager m_textures;
		MusicManager m_music;
		AudioSampleManager m_audioSamples;
		std::unique_ptr<audio::AudioSystem> m_audio;
		FontSheet m_fontSheet{};
		SdfFont m_msdfFont{};
		std::unordered_map<std::string, SdfFont> m_loadedFonts{};	// by name, without their pixels
		type::TypeGenerator m_typeGen{};
		sol::environment m_env;
		bool m_create_window{ true };

		std::string m_name{};
		std::string m_directory_name{};
		lua::Script* m_entryPoint{};
		Texture* m_atlasTexture{};

		bool m_loaded{ false };
		bool m_mainBindingsInitialized{ false };
		bool m_backgroundBindingsInitialized{ false };
		flag_set<lua::Permission> m_allowedPermissions;

		ax::Error initialise_background_worker(const std::vector<std::string>& args);
		void cleanup_bindings();
		void cleanup_native_module();
		BackgroundWorker m_backgroundWorker;
		std::unique_ptr<NativeTaskService> m_nativeTasks;
		// Set once shutdown has dropped the pending deferred calls: nothing may be queued for the main thread after that.
		std::atomic_bool m_deferredClosed{ false };
		std::mutex m_shared_mutex{};
		std::map<std::string, std::shared_ptr<ax::lua::SharedObject>> m_shared{};
		
		UserFileManager m_userFileManager;

		std::map<std::string, ConditionalBinding> m_conditionalBindings;
		std::mutex m_tempTexturesMutex{};
		TempTextureList m_tempTextures{};
	};
}
