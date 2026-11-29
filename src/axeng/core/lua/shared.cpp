#include "axeng/core/lua/shared.h"

#include "axeng/core/application.h"

#include "glm/glm.hpp"


sol::object copy_object(const sol::object& in, sol::state& state)
{
	const auto type{ in.get_type() };

	switch (type)
	{
		case sol::type::string:   return sol::make_object(state, in.as<std::string>());
		case sol::type::number:   return sol::make_object(state, in.as<double>());
		case sol::type::boolean:  return sol::make_object(state, in.as<bool>());

		case sol::type::userdata:
		{
			if (in.is<glm::vec2>()) {
				const auto& in_vec{ in.as<glm::vec2>() };
				return sol::make_object<glm::vec2>(state, in_vec.x, in_vec.y);
			}
			return {};
		}

		case sol::type::table:
		{
			auto orig = in.as<sol::table>();
			auto clone = state.create_table();

			for (const auto& [k, v] : orig)
				clone.set(copy_object(k, state), copy_object(v, state));

			return clone;
		}

		// todo?
		case sol::type::function:
		case sol::type::lightuserdata:

		// ignore
		case sol::type::thread:
		case sol::type::none:
		case sol::type::lua_nil:
		case sol::type::poly:
		default:
			return {};
	}
}

void ax::lua::SharedObject::signal(const std::string& key)
{
	EventHandler<int>* handler{ nullptr };
	{
		std::lock_guard lock{ m_signalsMutex };
		if (auto it = m_signals.find(key); it != m_signals.end())
			handler = &it->second;
	}
	// Signals are never removed, so the handler outlives the lock; firing only queues work, so no lock is held then.
	if (handler)
		handler->fire(0);
}

void ax::lua::SharedObject::on_signal(PostToOwner post, const std::string& key, sol::protected_function func)
{
	std::lock_guard lock{ m_signalsMutex };
	auto it = m_signals.try_emplace(key).first;
	// The callback runs on the subscriber's own thread, whichever thread signals.
	it->second.subscribe([callback = ThreadBoundFunction{ std::move(func), std::move(post) }](int)
	{
		callback.post_call("Error in signal callback");
	});
}

sol::object ax::lua::SharedObject::copy_object_to_shared(const sol::object& in)
{
	std::lock_guard lock{ m_sharedStateMutex };
	return copy_object(in, m_sharedState);
}

sol::object ax::lua::SharedObject::copy_object_from_shared(sol::state& copy_to, const sol::object& in)
{
	std::lock_guard lock{ m_sharedStateMutex };
	return copy_object(in, copy_to);
}

