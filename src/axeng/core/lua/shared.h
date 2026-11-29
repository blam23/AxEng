#pragma once

#include "axeng/core/event.h"
#include "axeng/core/forward.h"
#include "axeng/core/helpers.h"
#include "axeng/core/lua/lua_engine.h"
#include "axeng/core/lua/thread_bound_function.h"

#include <map>
#include <string>

namespace ax::lua
{
	class SharedObject
	{
	public:
		DISABLE_COPY_AND_MOVE(SharedObject);

		SharedObject() {}

		void set(const std::string& key, sol::object value)
		{
			std::lock_guard lock{ m_dataMutex };
			if (value == sol::nil)
				m_data.erase(key);
			else
				m_data[key] = copy_object_to_shared(value);
		}

		sol::object get(sol::state& copy_to, const std::string& key)
		{
			std::lock_guard lock{ m_dataMutex };
			if (auto it = m_data.find(key); it != m_data.end())
				return copy_object_from_shared(copy_to, it->second);
			return sol::nil;
		}

		void increment_ref_count()
		{
			m_refCount++;
		}

		uint32_t decrement_ref_count()
		{
			if (m_refCount > 0)
				return --m_refCount;
			return 0;
		}

		// Queues every callback subscribed to the signal on its subscriber's thread.
		void signal(const std::string& key);

		// Subscribes a callback, which is only ever called and released on the thread `post` queues work on.
		void on_signal(PostToOwner post, const std::string& key, sol::protected_function func);

	private:
		sol::state m_sharedState{};
		std::mutex m_sharedStateMutex{};

		std::mutex m_dataMutex{};
		std::map<std::string, sol::object> m_data{};
		std::atomic_uint32_t m_refCount{ 0 };

		sol::object copy_object_to_shared(const sol::object& in);
		sol::object copy_object_from_shared(sol::state& copy_to, const sol::object& in);

		std::mutex m_signalsMutex{};
		std::map <std::string, EventHandler<int>>m_signals{};
	};

	// What a script holds for a shared object: one reference, given back by release_shared. The application owns the
	// object, so a handle only watches it; once released (or once the object is gone) the handle refuses to be used.
	struct SharedHandle
	{
		std::weak_ptr<SharedObject> object;

		// The object, kept alive for the caller's use; raises a Lua error if this handle can no longer reach it.
		std::shared_ptr<SharedObject> lock() const
		{
			auto shared{ object.lock() };
			if (!shared)
				throw sol::error("shared object used after release_shared");
			return shared;
		}
	};
}