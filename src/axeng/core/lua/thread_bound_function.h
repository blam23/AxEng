#pragma once

#include "axeng/core/lua/lua_engine.h"

#include <functional>
#include <memory>
#include <utility>

namespace ax::lua
{
	// Queues work on the thread that owns a Lua state. Returns false when that thread no longer takes work; the work is
	// then released on the calling thread.
	using PostToOwner = std::function<bool(std::function<void()>)>;

	// A Lua function that other threads may hold, but that is only ever called and released on the thread that owns its
	// state: a Lua reference must never be touched from another thread.
	class ThreadBoundFunction
	{
	public:
		ThreadBoundFunction(sol::protected_function function, PostToOwner post)
			: m_post{ std::make_shared<PostToOwner>(std::move(post)) }
		{
			// The last holder may be on any thread, so the function itself is handed to its owner, and released wherever
			// the owner lets go of the queued work (after running it, or when dropping it at shutdown). If the owner no
			// longer takes work it is not running Lua either, and the function is released where it is.
			m_function = std::shared_ptr<sol::protected_function>(
				new sol::protected_function(std::move(function)),
				[post = m_post](sol::protected_function* f)
				{
					std::shared_ptr<sol::protected_function> owned{ f };
					(*post)([owned = std::move(owned)] {});
				});
		}

		// Calls the function on its owner's thread, later. Returns false if the owner no longer takes work.
		template <typename... Args>
		bool post_call(const char* what, Args... args) const
		{
			return (*m_post)([function = m_function, what, args...]
			{
				const sol::protected_function_result result{ (*function)(args...) };
				if (!result.valid())
				{
					const sol::error error = result;
					spdlog::error("{}: {}", what, error.what());
				}
			});
		}

	private:
		std::shared_ptr<PostToOwner> m_post;
		std::shared_ptr<sol::protected_function> m_function;
	};
}
