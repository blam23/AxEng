#pragma once

#include <cstdint>
#include <map>
#include <functional>
#include <memory>
#include <mutex>

#include "axeng/core/helpers.h"

namespace ax
{
	using EventID = std::uint16_t; // suitable for converting to and from Lua
	template <typename T_EVENT>
	class EventHandler
	{
		DISABLE_COPY_AND_MOVE(EventHandler<T_EVENT>);

		using T_FUNC = std::function<void(const T_EVENT&)>;

	public:
		EventHandler<T_EVENT>() = default;
		~EventHandler<T_EVENT>() = default;

		EventID subscribe(T_FUNC&& handler)
		{
			std::lock_guard lock{ m_subscriptionMutex };
			m_subscriptions.emplace(m_nextIdx, std::make_shared<Subscription>(std::move(handler), ++m_generation));
			return m_nextIdx++;
		}

		void unsubscribe(EventID id)
		{
			std::lock_guard lock{ m_subscriptionMutex };
			m_subscriptions.erase(id);
		}

		void unsubscribe_all()
		{
			std::lock_guard lock{ m_subscriptionMutex };
			m_subscriptions.clear();
		}

		bool has_subscribers() const
		{
			std::lock_guard lock{ m_subscriptionMutex };
			return !m_subscriptions.empty();
		}

		// Handlers may subscribe and unsubscribe (themselves included) while they are called: one removed during a fire is
		// not called after that, and one added during a fire is first called by the next. Other threads wait for the fire.
		void fire(T_EVENT&& eventData) const
		{
			std::lock_guard lock{ m_subscriptionMutex };
			const auto generation{ m_generation };
			for (auto it{ m_subscriptions.begin() }; it != m_subscriptions.end();)
			{
				const auto id{ it->first };
				if (it->second->generation <= generation)
				{
					// Held for the call, so a handler that unsubscribes itself is not destroyed while it runs.
					const auto subscription{ it->second };
					subscription->handler(eventData);
				}
				it = m_subscriptions.upper_bound(id);
			}
		}

	private:
		struct Subscription
		{
			Subscription(T_FUNC&& f, std::uint64_t g) : handler{ std::move(f) }, generation{ g } {}
			T_FUNC handler;
			std::uint64_t generation;
		};

		std::map<EventID, std::shared_ptr<Subscription>> m_subscriptions{};
		// Recursive so that handlers can change the subscriptions from inside a fire.
		mutable std::recursive_mutex m_subscriptionMutex{};
		EventID m_nextIdx{ 0 };
		std::uint64_t m_generation{ 0 };
	};
};