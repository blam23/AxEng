#pragma once

#include <GLFW/glfw3.h>
#undef APIENTRY

#include <mutex>
#include <vector>

#include "axeng/core/event.h"

namespace ax::input
{
	using Key = int;
	inline constexpr Key media_key_play_pause{ GLFW_KEY_LAST + 1 };
	inline constexpr Key media_key_next{ GLFW_KEY_LAST + 2 };
	inline constexpr Key media_key_previous{ GLFW_KEY_LAST + 3 };

	struct KeyEvent
	{
		bool pressed;
		int mods;
	};

	struct AnyKeyEvent
	{
		Key key;
		bool pressed;
		int mods;
	};
	using AnyKeyEventHandler = ax::EventHandler<AnyKeyEvent>;

	struct CharEvent
	{
		unsigned int codepoint;
	};
	using CharEventHandler = ax::EventHandler<CharEvent>;

	class KeyEventHandler final 
		: public ax::EventHandler<KeyEvent>
	{
	public:
		static void register_events(GLFWwindow* window);
		static void cleanup_events(GLFWwindow* window);
		static bool is_key_pressed(Key key);
		static void dispatch_external_key(Key key, bool pressed, int mods = 0);
		static void dispatch_external_char(unsigned int codepoint);
		inline static AnyKeyEventHandler globalEventHandler{};
		inline static CharEventHandler charEventHandler{};

		KeyEventHandler(Key key);
		~KeyEventHandler();

	private:
		static void glfw_callback(GLFWwindow* window, int key, int scancode, int action, int mods);
		static void glfw_char_callback(GLFWwindow* window, unsigned int codepoint);
		inline static std::vector<KeyEventHandler*> s_eventHandlers{};
		inline static std::mutex s_handlerMutex{};
		inline static std::vector<bool> s_keyMap{};

		Key m_key;
	};
}