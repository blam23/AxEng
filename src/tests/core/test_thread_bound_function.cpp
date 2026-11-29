#include "gtest/gtest.h"
#include "axeng/core/lua/shared.h"
#include "axeng/core/lua/thread_bound_function.h"

#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    // Stands in for the thread that owns a Lua state: work queued here only runs when the test drains it.
    struct OwnerQueue
    {
        std::mutex mutex;
        std::vector<std::function<void()>> work;
        std::vector<std::thread::id> postedFrom;
        bool accepting{ true };

        ax::lua::PostToOwner post()
        {
            return [this](std::function<void()> item)
            {
                std::lock_guard lock{ mutex };
                postedFrom.push_back(std::this_thread::get_id());
                if (!accepting)
                    return false;
                work.push_back(std::move(item));
                return true;
            };
        }

        std::size_t drain()
        {
            std::vector<std::function<void()>> items;
            {
                std::lock_guard lock{ mutex };
                items.swap(work);
            }
            for (auto& item : items)
                item();
            return items.size();
        }
    };
}

// Dropping the last copy on another thread hands the function back to its owner instead of releasing it there.
TEST(ThreadBoundFunctionTests, LastCopyDroppedElsewhereIsReleasedByTheOwner)
{
    sol::state lua;
    OwnerQueue owner;
    {
        ax::lua::ThreadBoundFunction function{ lua.load("return 1").get<sol::protected_function>(), owner.post() };
        std::thread other{ [held = std::move(function)]() mutable { (void)held; } };
        other.join();
    }
    ASSERT_EQ(owner.postedFrom.size(), 1u);
    EXPECT_NE(owner.postedFrom[0], std::this_thread::get_id());
    EXPECT_EQ(owner.drain(), 1u);
}

// A call asked for on another thread runs on the owner's thread, not the caller's.
TEST(ThreadBoundFunctionTests, CallsRunOnTheOwnersThread)
{
    sol::state lua;
    lua.open_libraries();
    OwnerQueue owner;
    lua["calls"] = 0;
    ax::lua::ThreadBoundFunction function{ lua.load("calls = calls + 1").get<sol::protected_function>(), owner.post() };
    std::thread other{ [&function]() { EXPECT_TRUE(function.post_call("test callback")); } };
    other.join();
    EXPECT_EQ(lua["calls"].get<int>(), 0);
    owner.drain();
    EXPECT_EQ(lua["calls"].get<int>(), 1);
}

// When the owner takes no more work (it has stopped), the call is refused and the function is released in place.
TEST(ThreadBoundFunctionTests, RefusedWhenTheOwnerHasStopped)
{
    sol::state lua;
    OwnerQueue owner;
    owner.accepting = false;
    {
        ax::lua::ThreadBoundFunction function{ lua.load("return 1").get<sol::protected_function>(), owner.post() };
        EXPECT_FALSE(function.post_call("test callback"));
    }
    EXPECT_EQ(owner.drain(), 0u);
}

// A signal only queues its callbacks, so a callback may use the shared object (or signal again) without deadlocking.
TEST(ThreadBoundFunctionTests, SignalCallbacksRunOnTheSubscribersThread)
{
    sol::state lua;
    lua.open_libraries();
    OwnerQueue owner;
    ax::lua::SharedObject shared;
    lua.set_function("set_shared", [&shared](const std::string& key, sol::object value) { shared.set(key, std::move(value)); });
    lua.set_function("signal_shared", [&shared](const std::string& key) { shared.signal(key); });
    shared.on_signal(owner.post(), "go",
        lua.load("ran = true set_shared('seen', true) signal_shared('again')").get<sol::protected_function>());

    std::thread other{ [&shared]() { shared.signal("go"); } };
    other.join();
    EXPECT_FALSE(lua["ran"].valid()) << "the callback ran on the signalling thread";
    EXPECT_EQ(owner.drain(), 1u);
    EXPECT_TRUE(lua["ran"].get<bool>());
    EXPECT_TRUE(shared.get(lua, "seen").as<bool>());
}
