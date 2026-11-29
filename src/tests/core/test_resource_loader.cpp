#include "gtest/gtest.h"
#include "tests/main/log_capture.h"
#include "axeng/core/resource_loader.h"

#include <minizip-ng/mz.h>
#include <minizip-ng/mz_strm.h>
#include <minizip-ng/mz_zip.h>
#include <minizip-ng/mz_zip_rw.h>

#include <filesystem>
#include <fstream>
#include <optional>

#ifdef _WIN32
#include "axeng/core/windows_include.h"
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

using namespace ax;
namespace fs = std::filesystem;

TEST(EmbeddedResourceLoaderTests, LoadExistingResource_ReturnsExpectedData)
{
    // Source buffer that stays alive for the loader's lifetime
    static uint8_t src[] = { 0x10, 0x20, 0x30, 0x40 };

    EmbeddedResourceLayout layout;
    layout.emplace("myres", EmbeddedResource{ src, sizeof(src) });

    EmbeddedResourceLoader loader(std::move(layout));

    const auto res = loader.load("myres");
    ASSERT_TRUE(res.has_value());

    const auto& vec = res.value();
    EXPECT_EQ(vec.size(), sizeof(src));
    for (size_t i = 0; i < sizeof(src); i++)
        EXPECT_EQ(vec[i], src[i]);
}

TEST(EmbeddedResourceLoaderTests, LoadMissingResource_ReturnsNotFoundError)
{
    EmbeddedResourceLayout layout; // empty
    EmbeddedResourceLoader loader(std::move(layout));

    const auto res = loader.load("does_not_exist");
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ResourceLoadError::NotFound);
}

TEST(EmbeddedResourceLoaderTests, LoadEmptyResource_ReturnsEmptyVector)
{
    static uint8_t dummy = 0xFF;
    EmbeddedResourceLayout layout;

    // Provide a valid pointer but zero size
    layout.emplace("empty", EmbeddedResource{ &dummy, 0 });

    EmbeddedResourceLoader loader(std::move(layout));

    const auto res = loader.load("empty");
    ASSERT_TRUE(res.has_value());
    const auto& vec = res.value();
    EXPECT_TRUE(vec.empty());
}

TEST(DirectoryResourceLoaderTests, LoadFile_ReturnsContents)
{
    const auto tmp = fs::temp_directory_path() / "axeng_test_dir_loadfile";
    fs::create_directories(tmp);

    const auto filename = "test.bin";
    const auto filepath = tmp / filename;

    std::vector<uint8_t> expected{ 1, 2, 3, 4, 5 };
    {
        std::ofstream out(filepath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(expected.data()), expected.size());
    }

    DirectoryResourceLoader loader(tmp);
    const auto res = loader.load(filename);
    ASSERT_TRUE(res.has_value());
    const auto& vec = res.value();
    EXPECT_EQ(vec.size(), expected.size());
    EXPECT_EQ(vec, expected);

    std::error_code ec;
    fs::remove_all(tmp, ec);
}

TEST(DirectoryResourceLoaderTests, LoadMissingFile_ReturnsNotFound)
{
    testlog::LogCapture::instance().expect_total_error_count(1);

    const auto tmp = fs::temp_directory_path() / "axeng_test_dir_missing";
    fs::create_directories(tmp);

    DirectoryResourceLoader loader(tmp);
    const auto res = loader.load("no_such_file.bin");
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ResourceLoadError::NotFound);

    std::error_code ec;
    fs::remove_all(tmp, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";
}

TEST(DirectoryResourceLoaderTests, LoadDirectoryAsFile_ReturnsCantOpen)
{
    testlog::LogCapture::instance().expect_total_error_count(2);

    const auto tmp = fs::temp_directory_path() / "axeng_test_dir_isdir";
    fs::create_directories(tmp);

    // Create a subdirectory and attempt to load it as if it were a file.
    const auto subdir = tmp / "subdir";
    fs::create_directories(subdir);

    DirectoryResourceLoader loader(tmp);
    const auto res = loader.load("subdir");

    // Exists -> file.open should fail -> CantOpen
    EXPECT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ResourceLoadError::CantOpen);

    std::error_code ec;
    fs::remove_all(tmp, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";
}

TEST(ResourceTests, LoadAndLoadAsText_WithEmbeddedLoader)
{
    static uint8_t data[] = { 'H','e','l','l','o',' ', 'W','o','r','l','d','\n' };
    EmbeddedResourceLayout layout;
    layout.emplace("greet.txt", EmbeddedResource{ data, sizeof(data) });

    ResourceLoader loader = EmbeddedResourceLoader(std::move(layout));

    const auto bytes = Resource::load(loader, "greet.txt");
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ(bytes.value().size(), sizeof(data));

    const auto text = Resource::load_as_text(loader, "greet.txt");
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(text.value(), std::string(reinterpret_cast<char*>(data), sizeof(data)));
}

TEST(ResourceTests, LoadWithDirectoryLoader_ViaResourceVariant)
{
    const auto tmp = fs::temp_directory_path() / "axeng_test_dir_variant";
    fs::create_directories(tmp);

    const auto filename = "hello.txt";
    const auto filepath = tmp / filename;
    const std::string content = "line1\nline2\n";
    {
        std::ofstream out(filepath, std::ios::binary);
        out << content;
    }

    ResourceLoader loader = DirectoryResourceLoader{ tmp };

    const auto bytes = Resource::load(loader, filename);
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ(std::string(bytes.value().begin(), bytes.value().end()), content);

    const auto text = Resource::load_as_text(loader, filename);
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(text.value(), content);

    std::error_code ec;
    fs::remove_all(tmp, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";
}


TEST(EmbeddedResourceLoaderTest, LoadReturnsData)
{
    static uint8_t data[] = { 0x01, 0x02, 0x03, 0x04 };
    EmbeddedResourceLayout layout;
    // key is a string literal so the string_view remains valid
    layout.emplace("res.bin", EmbeddedResource{ data, sizeof(data) });

    EmbeddedResourceLoader loader(std::move(layout));
    auto ret = loader.load("res.bin");

    ASSERT_TRUE(ret.has_value());
    std::vector<uint8_t> expected(std::begin(data), std::end(data));
    EXPECT_EQ(ret.value(), expected);
}

TEST(EmbeddedResourceLoaderTest, LoadNotFound)
{
    EmbeddedResourceLayout layout;
    static uint8_t data[] = { 0xFF };
    layout.emplace("present.bin", EmbeddedResource{ data, sizeof(data) });

    EmbeddedResourceLoader loader(std::move(layout));
    auto ret = loader.load("missing.bin");

    EXPECT_FALSE(ret.has_value());
    EXPECT_EQ(ret.error(), ResourceLoadError::NotFound);
}

TEST(ResourceTest, LoadAsTextWithEmbedded)
{
    const std::string text = "embedded text";
    static uint8_t buf[] = { 'e','m','b','e','d','d','e','d',' ','t','e','x','t' };
    EmbeddedResourceLayout layout;
    layout.emplace("foo.txt", EmbeddedResource{ buf, sizeof(buf) });

    ResourceLoader loader = EmbeddedResourceLoader(std::move(layout));
    auto ret = Resource::load_as_text(loader, "foo.txt");

    ASSERT_TRUE(ret.has_value());
    EXPECT_EQ(ret.value(), text);
}

TEST(ResourceTest, LoadNotFoundDirectoryThroughResource)
{
    testlog::LogCapture::instance().expect_total_error_count(1);

    const fs::path tempDir = fs::temp_directory_path() / "AxEng_ResourceLoaderTests_NotFound";
    fs::create_directories(tempDir);
    ResourceLoader loader = DirectoryResourceLoader{ tempDir };

    auto ret = Resource::load(loader, "does_not_exist.bin");
    EXPECT_FALSE(ret.has_value());
    EXPECT_EQ(ret.error(), ResourceLoadError::NotFound);

    std::error_code ec;
    fs::remove_all(tempDir, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";
}

TEST(ZipResourceLoaderTest, SetupFailsWhenFileMissing)
{
    testlog::LogCapture::instance().expect_total_error_count(1);

    const fs::path missingZip = fs::temp_directory_path() / "AxEng_ZipTests_nonexistent.zip";
    // Ensure it does not exist
    std::error_code ec;
    fs::remove(missingZip, ec);

    ZipResourceLoader loader(missingZip);
    auto setupErr = loader.setup();

    ASSERT_TRUE(setupErr.has_value());
    EXPECT_EQ(setupErr.value(), ResourceLoadError::NotFound);
}

TEST(ZipResourceLoaderTest, SetupLoadAndCleanupSucceeds)
{
    const fs::path baseDir = fs::temp_directory_path() / "AxEng_ZipTests";
    const fs::path filePath = baseDir / "data.txt";
    const fs::path zipPath = baseDir / "archive.zip";

    std::error_code ec;
    fs::create_directories(baseDir, ec);
    ASSERT_FALSE(ec) << "Failed to create temp dir: " << ec.message();

    const std::string contents = "Hello from zip!";
    {
        std::ofstream ofs(filePath, std::ios::binary);
        ASSERT_TRUE(ofs.is_open());
        ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    }

    void* writer{ mz_zip_writer_create() };
    ASSERT_NE(writer, nullptr);
    ASSERT_EQ(mz_zip_writer_open_file(writer, zipPath.string().c_str(), 0, 0), MZ_OK);
    mz_zip_writer_set_compress_method(writer, MZ_COMPRESS_METHOD_DEFLATE);
    mz_zip_writer_set_compress_level(writer, MZ_COMPRESS_LEVEL_NORMAL);
    ASSERT_EQ(mz_zip_writer_add_file(writer, filePath.string().c_str(), "data.txt"), MZ_OK);
    ASSERT_EQ(mz_zip_writer_close(writer), MZ_OK);
    mz_zip_writer_delete(&writer);
    ASSERT_TRUE(fs::exists(zipPath)) << "Zip file was not created";

    ZipResourceLoader loader(zipPath);
    auto setupErr = loader.setup();
    ASSERT_FALSE(setupErr.has_value()) << "setup() returned error";

    auto data = loader.load("data.txt");
    ASSERT_TRUE(data.has_value());
    std::string loaded(data->begin(), data->end());
    EXPECT_EQ(loaded, contents);

    // A path is a view and need not be null-terminated: only the viewed characters name the entry.
    const std::string longer{ "data.txt.missing" };
    auto viewed = loader.load(std::string_view{ longer }.substr(0, 8));
    ASSERT_TRUE(viewed.has_value());
    EXPECT_EQ(std::string(viewed->begin(), viewed->end()), contents);
    EXPECT_TRUE(loader.contains(std::string_view{ longer }.substr(0, 8)));

    auto cleanupErr = loader.cleanup();
    EXPECT_FALSE(cleanupErr.has_value()) << "cleanup() returned error";

    fs::remove(zipPath, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";

    fs::remove(filePath, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";

    fs::remove(baseDir, ec);
    EXPECT_EQ(0, ec.value()) << "Failed to cleanup test!";

}

namespace
{
    // Bytes the C heap currently has handed out, or nothing where the platform can't say.
    std::optional<std::size_t> heap_in_use()
    {
#ifdef _WIN32
        // The UCRT allocates from the process heap: add up the blocks in use.
        const auto heap{ GetProcessHeap() };
        if (!HeapLock(heap))
            return std::nullopt;
        std::size_t total{};
        PROCESS_HEAP_ENTRY entry{};
        while (HeapWalk(heap, &entry))
        {
            if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY)
                total += entry.cbData;
        }
        HeapUnlock(heap);
        return total;
#elif defined(__GLIBC__)
        return mallinfo2().uordblks;
#else
        return std::nullopt;
#endif
    }
}

TEST(ZipResourceLoaderTest, SetupThenCleanupReleasesEverything)
{
    const fs::path baseDir = fs::temp_directory_path() / "AxEng_ZipLeakTests";
    const fs::path filePath = baseDir / "hello.txt";
    const fs::path zipPath = baseDir / "archive.zip";

    std::error_code ec;
    fs::create_directories(baseDir, ec);
    ASSERT_FALSE(ec) << "Failed to create temp dir: " << ec.message();
    std::ofstream{ filePath, std::ios::binary } << "hello";

    void* writer{ mz_zip_writer_create() };
    ASSERT_NE(writer, nullptr);
    ASSERT_EQ(mz_zip_writer_open_file(writer, zipPath.string().c_str(), 0, 0), MZ_OK);
    ASSERT_EQ(mz_zip_writer_add_file(writer, filePath.string().c_str(), "hello.txt"), MZ_OK);
    ASSERT_EQ(mz_zip_writer_close(writer), MZ_OK);
    mz_zip_writer_delete(&writer);

    const auto loadOnce = [&zipPath]()
    {
        ZipResourceLoader loader{ zipPath };
        ASSERT_FALSE(loader.setup().has_value());
        const auto bytes{ loader.load("hello.txt") };
        ASSERT_TRUE(bytes.has_value());
        EXPECT_EQ(std::string(bytes->begin(), bytes->end()), "hello");
        ASSERT_FALSE(loader.cleanup().has_value());
    };

    // The test log keeps every message, so quiet the debug lines while measuring.
    const auto logLevel{ spdlog::get_level() };
    spdlog::set_level(spdlog::level::warn);
    // Warm up first: anything allocated once, and the allocator's own size-class pools, grow during the first rounds.
    for (int round{}; round < 6000; ++round)
        loadOnce();
    const auto before{ heap_in_use() };
    constexpr int rounds{ 2000 };
    if (before)
    {
        for (int round{}; round < rounds; ++round)
            loadOnce();
    }
    const auto after{ heap_in_use() };
    spdlog::set_level(logLevel);
    if (!before)
        GTEST_SKIP() << "this platform can't report heap usage";
    ASSERT_TRUE(after.has_value());
    const auto grown{ *after > *before ? *after - *before : 0 };
    // A loader that frees what it allocates leaves the heap where it was, give or take allocator noise.
    EXPECT_LT(grown, std::size_t{ 16 * 1024 }) << "the heap grew by " << grown << " bytes over " << rounds
        << " setup/cleanup rounds (" << grown / rounds << " bytes a round)";

    fs::remove_all(baseDir, ec);
}
