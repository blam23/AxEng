#include "gtest/gtest.h"
#include "axeng/core/application.h"
#include "axeng/core/user_files.h"
#include "axeng/core/lua/bindings/lua_user_io_bindings.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <type_traits>
#include <vector>

static_assert(!std::is_move_constructible_v<ax::UserFileHandle>);
static_assert(!std::is_copy_constructible_v<ax::UserFileHandle>);

class UserFileManagerTests : public testing::Test
{
protected:
    void SetUp() override
    {
        const auto name = "axeng_test_user_files_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const std::string manifest = "manifest = { name = '" + name +
            "', headless = true, permissions = {}, scripts = { main = 'main.lua' }, entry_point = 'main' }";
        static constexpr char main_script[] = "return 0";
        ax::EmbeddedResourceLayout layout;
        layout.emplace("manifest.luac", ax::EmbeddedResource{
            reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size() });
        layout.emplace("main.lua", ax::EmbeddedResource{
            reinterpret_cast<const uint8_t*>(main_script), sizeof(main_script) - 1 });
        auto app = ax::Application::from_embedded({}, std::move(layout));
        directory = std::filesystem::current_path() / name;
        app.set_user_directory(directory);
        ASSERT_TRUE(app.try_load({}, wgpu::BackendType::Undefined));
        ASSERT_EQ(manager.set_application(app, directory), ax::Error::Success);
        filepath = directory / filename;
        std::ofstream file(filepath, std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file << "user file contents";
        ASSERT_TRUE(file.good());
    }

    void TearDown() override
    {
        std::error_code error;
        if (!filepath.empty())
            std::filesystem::remove(filepath, error);
        EXPECT_FALSE(error) << error.message();
        if (!directory.empty())
            std::filesystem::remove(directory, error);
        EXPECT_FALSE(error) << error.message();
    }

    std::string filename = "contents.txt";
    std::filesystem::path filepath;
    std::filesystem::path directory;
    ax::UserFileManager manager;
};

TEST_F(UserFileManagerTests, OpeningMoreFilesPreservesExistingHandles)
{
    std::vector<std::shared_ptr<ax::UserFileHandle>> handles;
    for (int i = 0; i < 64; ++i)
    {
        auto handle = manager.open_file(filename, "r");
        ASSERT_NE(handle, nullptr);
        ASSERT_TRUE(handle->file.is_open());
        handles.push_back(handle);
    }

    for (const auto& handle : handles)
    {
        EXPECT_EQ(handle->read_all(), "user file contents");
        handle->close();
    }
}

TEST_F(UserFileManagerTests, ClosingMiddleFilePreservesOtherHandles)
{
    auto first = manager.open_file(filename, "r");
    auto middle = manager.open_file(filename, "r");
    auto last = manager.open_file(filename, "r");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(last, nullptr);

    middle->close();
    EXPECT_EQ(first->read_all(), "user file contents");
    EXPECT_EQ(last->read_all(), "user file contents");
    first->close();
    last->close();
}

TEST_F(UserFileManagerTests, ClosedHandleReadsNothingAndWritesFail)
{
    auto handle = manager.open_file(filename, "r");
    ASSERT_NE(handle, nullptr);
    handle->close();
    handle->close(); // closing twice does nothing
    EXPECT_EQ(handle->read_all(), "");
    EXPECT_EQ(handle->read_line(), "");
    EXPECT_FALSE(handle->write("more"));
}

TEST_F(UserFileManagerTests, ReopeningClosedFileSucceeds)
{
    auto handle = manager.open_file(filename, "r");
    ASSERT_NE(handle, nullptr);
    ASSERT_TRUE(handle->file.is_open());
    handle->close();

    auto reopened = manager.open_file(filename, "r");
    ASSERT_NE(reopened, nullptr);
    ASSERT_TRUE(reopened->file.is_open());
    reopened->close();
}

TEST_F(UserFileManagerTests, OpeningMissingFileFails)
{
    EXPECT_EQ(manager.open_file("missing.txt", "r"), nullptr);
}

TEST_F(UserFileManagerTests, WritingReportsSuccess)
{
    auto handle = manager.open_file(filename, "w");
    ASSERT_NE(handle, nullptr);
    EXPECT_TRUE(handle->write("updated contents"));
    handle->close();

    std::ifstream file(filepath, std::ios::binary);
    ASSERT_TRUE(file.is_open());
    std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, "updated contents");
}

TEST_F(UserFileManagerTests, RemovingFileDeletesIt)
{
    EXPECT_TRUE(manager.remove_file(filename));
    EXPECT_FALSE(std::filesystem::exists(filepath));
    EXPECT_FALSE(manager.remove_file(filename));
}

TEST_F(UserFileManagerTests, RemovingMissingFileFails)
{
    EXPECT_FALSE(manager.remove_file("missing.txt"));
}

#include "tests/main/log_capture.h"
TEST_F(UserFileManagerTests, CannotRemoveFilesOutsideAllowedDirectory)
{
    testlog::LogCapture::instance().expect_total_error_count(1);

    EXPECT_FALSE(manager.remove_file("../outside.txt"));
    EXPECT_TRUE(std::filesystem::exists(filepath));
}

TEST_F(UserFileManagerTests, CannotOpenFilesOutsideAllowedDirectory)
{
    testlog::LogCapture::instance().expect_total_error_count(3);

    auto handle = manager.open_file("../outside.txt", "w");
    EXPECT_EQ(handle, nullptr);

    auto handle2 = manager.open_file("/absolute/path/outside.txt", "w");
    EXPECT_EQ(handle2, nullptr);

    auto handle3 = manager.open_file("C://absolute/path/outside.txt", "w");
    EXPECT_EQ(handle3, nullptr);
}

// A Lua handle kept after close() must fail, not write into the file opened after it.
TEST(UserFileLuaHandleTests, WriteThroughClosedHandleDoesNotReachAnotherFile)
{
    const auto name{ "axeng_test_user_io_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) };
    const auto directory{ std::filesystem::current_path() / name };
    const std::string manifest{ "manifest = { name = '" + name
        + "', headless = true, permissions = { 'io' }, scripts = { main = 'main.lua' }, entry_point = 'main' }" };
    static constexpr char entry_point[] = "return 0";
    ax::EmbeddedResourceLayout layout;
    layout.emplace("manifest.lua", ax::EmbeddedResource{ reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size() });
    layout.emplace("main.lua", ax::EmbeddedResource{ reinterpret_cast<const uint8_t*>(entry_point), sizeof(entry_point) - 1 });
    flag_set<ax::lua::Permission> permissions;
    permissions |= ax::lua::Permission::IO;
    auto app{ ax::Application::from_embedded(permissions, std::move(layout)) };
    app.set_user_directory(directory);
    ASSERT_TRUE(app.try_load({}, wgpu::BackendType::Undefined));

    sol::state lua;
    lua.open_libraries();
    lua["app"] = lua.create_table();
    ax::lua::bindings::setup_user_io_bindings(app, lua, true);
    const auto result{ lua.safe_script(R"(
        local first = app.user_io.open('first.txt', 'w')
        first:write('first')
        first:close()
        -- Open enough files afterwards that a freed handle's memory would be handed out again.
        local others = {}
        for i = 1, 64 do
            others[i] = app.user_io.open('other_' .. i .. '.txt', 'w')
        end
        local ok, wrote = pcall(first.write, first, 'stale write')
        local read_ok, read = pcall(first.read_all, first)
        pcall(first.close, first)
        for i = 1, 64 do
            others[i]:close()
        end
        return ok and wrote == true, read_ok and read ~= ''
    )", sol::script_pass_on_error) };
    ASSERT_TRUE(result.valid());
    const bool staleWriteSucceeded{ result.get<bool>(0) };
    const bool staleReadReturnedData{ result.get<bool>(1) };

    std::vector<std::string> written;
    for (int i = 1; i <= 64; ++i)
    {
        std::ifstream file{ directory / ("other_" + std::to_string(i) + ".txt"), std::ios::binary };
        const std::string contents{ std::istreambuf_iterator<char>{ file }, std::istreambuf_iterator<char>{} };
        if (!contents.empty())
            written.push_back("other_" + std::to_string(i) + ".txt");
    }
    std::error_code error;
    std::filesystem::remove_all(directory, error);

    EXPECT_FALSE(staleWriteSucceeded) << "write() through a closed handle reported success";
    EXPECT_FALSE(staleReadReturnedData) << "read_all() through a closed handle returned data";
    EXPECT_TRUE(written.empty()) << "a write through the closed handle ended up in " << testing::PrintToString(written);
}
