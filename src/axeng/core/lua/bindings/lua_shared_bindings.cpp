#include "axeng/core/lua/bindings/lua_shared_bindings.h"
#include "axeng/core/application.h"

void ax::lua::bindings::setup_shared_bindings(ax::Application& app, sol::state& state, bool mainThread)
{
	auto app_table{ state["app"].get<sol::table>() };
	app_table["get_or_create_shared"] =
		[&app](const std::string& name) -> ax::lua::SharedHandle
		{
			std::lock_guard lock{ app.m_shared_mutex };
			auto& object{ app.m_shared[name] };
			if (!object)
				object = std::make_shared<ax::lua::SharedObject>();
			object->increment_ref_count();
			return ax::lua::SharedHandle{ object };
		};

	app_table["release_shared"] =
		[&app](ax::lua::SharedHandle& handle)
		{
			// Releasing empties the handle, so every copy of it in the script stops working and a second release does nothing.
			std::lock_guard lock{ app.m_shared_mutex };
			const auto object{ handle.object.lock() };
			handle.object.reset();
			if (!object || object->decrement_ref_count() != 0)
				return;
			for (auto it{ app.m_shared.begin() }; it != app.m_shared.end(); ++it)
			{
				if (it->second == object)
				{
					app.m_shared.erase(it);
					break;
				}
			}
		};

	app_table["signal"] =
		[](const ax::lua::SharedHandle& handle, const std::string& signalName)
		{
			handle.lock()->signal(signalName);
		};

	// Callbacks go back to the thread of the script that subscribed: the main loop, or the background worker.
	ax::lua::PostToOwner post{ mainThread
		? ax::lua::PostToOwner{ [&app](std::function<void()> work) { return app.try_call_deferred(std::move(work)); } }
		: ax::lua::PostToOwner{ [&app](std::function<void()> work) { return app.m_backgroundWorker.try_post(std::move(work)); } } };
	app_table["on_signal"] =
		[post](const ax::lua::SharedHandle& handle, const std::string& signalName, sol::protected_function function)
		{
			handle.lock()->on_signal(post, signalName, std::move(function));
		};

	state.new_usertype<ax::lua::SharedHandle>
	(
		"shared",
		sol::no_constructor,
		"set", [](const ax::lua::SharedHandle& handle, const std::string& key, sol::object value)
		{
			handle.lock()->set(key, std::move(value));
		},
		"get", [&state](const ax::lua::SharedHandle& handle, const std::string& key)
		{
			return handle.lock()->get(state, key);
		}
	);
}
