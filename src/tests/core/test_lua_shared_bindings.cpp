#include "gtest/gtest.h"
#include "axeng/core/application.h"
#include "axeng/core/lua/bindings/lua_shared_bindings.h"

#include <chrono>
#include <string>

namespace
{
    // The embedded resources point into the manifest text, so the caller keeps it alive.
    std::string make_manifest()
    {
        const auto name{ "axeng_test_shared_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
        return "manifest = { name = '" + name
            + "', headless = true, permissions = {}, scripts = { main = 'main.lua' }, entry_point = 'main' }";
    }

    ax::Application make_app(const std::string& manifest)
    {
        static constexpr char entry_point[] = "return 0";
        ax::EmbeddedResourceLayout layout;
        layout.emplace("manifest.lua", ax::EmbeddedResource{ reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size() });
        layout.emplace("main.lua", ax::EmbeddedResource{ reinterpret_cast<const uint8_t*>(entry_point), sizeof(entry_point) - 1 });
        return ax::Application::from_embedded({}, std::move(layout));
    }
}

// A handle kept after release_shared must not reach the shared object created after it.
TEST(LuaSharedBindings, HandleUsedAfterReleaseDoesNotReachAnotherObject)
{
    const auto manifest{ make_manifest() };
    auto app{ make_app(manifest) };
    ASSERT_TRUE(app.try_load({}, wgpu::BackendType::Undefined));

    sol::state lua;
    lua.open_libraries();
    lua["app"] = lua.create_table();
    ax::lua::bindings::setup_shared_bindings(app, lua, true);
    const auto result{ lua.safe_script(R"(
        local first = app.get_or_create_shared('test_first')
        first:set('owner', 'first')
        app.release_shared(first)
        local second = app.get_or_create_shared('test_second')
        local wrote = pcall(first.set, first, 'owner', 'stale handle')
        pcall(app.release_shared, first)
        return second:get('owner'), wrote
    )", sol::script_pass_on_error) };
    ASSERT_TRUE(result.valid());
    const sol::object owner{ result.get<sol::object>(0) };
    const bool staleWriteSucceeded{ result.get<bool>(1) };

    EXPECT_EQ(owner.get_type(), sol::type::lua_nil)
        << "the write through the released handle landed in a different shared object";
    EXPECT_FALSE(staleWriteSucceeded) << "set() through a released handle should raise an error";
}

// Each handle holds one reference: releasing one leaves the object alive for the others.
TEST(LuaSharedBindings, ObjectLivesUntilEveryHandleIsReleased)
{
    const auto manifest{ make_manifest() };
    auto app{ make_app(manifest) };
    ASSERT_TRUE(app.try_load({}, wgpu::BackendType::Undefined));

    sol::state lua;
    lua.open_libraries();
    lua["app"] = lua.create_table();
    ax::lua::bindings::setup_shared_bindings(app, lua, true);
    const auto result{ lua.safe_script(R"(
        local a = app.get_or_create_shared('test_shared')
        local b = app.get_or_create_shared('test_shared')
        a:set('value', 7)
        app.release_shared(a)
        app.release_shared(a) -- a second release of the same handle does nothing
        local kept = b:get('value')
        app.release_shared(b)
        local fresh = app.get_or_create_shared('test_shared')
        local after = fresh:get('value')
        app.release_shared(fresh)
        return kept, after
    )", sol::script_pass_on_error) };
    ASSERT_TRUE(result.valid()) << sol::error{ result }.what();
    EXPECT_EQ(result.get<sol::object>(0).as<double>(), 7.0);
    EXPECT_EQ(result.get<sol::object>(1).get_type(), sol::type::lua_nil);
}
