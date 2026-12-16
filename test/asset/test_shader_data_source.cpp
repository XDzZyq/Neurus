#include "asset/AssetStore.hpp"
#include "asset/data/ShaderData.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace neurus {
namespace {

namespace fs = std::filesystem;

TEST(AssetPathTest, DocumentRelativeRootsAndShaderIncludes)
{
	const auto package = AssetStore::CreateTransient();
	const auto root = package.Root() / "documents";
	ASSERT_TRUE(fs::create_directories(root / "shaders/parts"));
	const auto store = AssetStore::Open(root);
	const std::string leaf = "色彩.glsl";
	const std::string bytes = "const uint tint = 73u;\n";
	std::ofstream(root / "shaders/main.glsl") << "#include \"parts/header.glsl\"\n";
	std::ofstream(root / "shaders/parts/header.glsl") << "#include \"" << leaf << "\"\n";
	std::ofstream(root / "shaders/parts" / Utf8AssetPath(leaf)) << bytes;
	std::ofstream(root / Utf8AssetPath(leaf)) << "wrong base\n";

	const auto main = store.Bind("shaders/main.glsl");
	EXPECT_EQ(main, store.Bind(main.Path()));
	EXPECT_NE(main, package.Bind(main.Path()));
	EXPECT_NE(main, AssetPath(main.Path()));
	const auto before = store.Dependencies();
	const auto header = main.Relative("parts/header.glsl");
	const auto color = header.Relative(leaf);
	EXPECT_EQ(store.Dependencies(), before);
	EXPECT_EQ(color.Resolve(), fs::canonical(root / "shaders/parts" / Utf8AssetPath(leaf)));
	EXPECT_EQ(store.Dependencies(), before);
	const auto expanded = ShaderData::ReadSource(main);
	ASSERT_TRUE(expanded);
	EXPECT_EQ(*expanded, bytes);
	const AssetDependencies loaded{{main.Path(), {header.Path()}}, {header.Path(), {color.Path()}}};
	EXPECT_EQ(store.Dependencies(), loaded);
}

TEST(AssetPathTest, MissingSourceReportsDocumentAndDoesNotUseBuiltIns)
{
	const auto directory = AssetStore::CreateTransient();
	const auto store = AssetStore::Open(directory.Root(), AssetAccess::Project).ForDocument("owner.json.assets");
	const auto missing = store.Bind("res/shaders/compute/compose.comp.glsl");
	std::string error;
	EXPECT_FALSE(ShaderData::ReadSource(missing, &error));
	EXPECT_NE(error.find(missing.Path()), std::string::npos) << error;
	EXPECT_NE(error.find("owner.json"), std::string::npos) << error;
}

TEST(AssetPathTest, NestedDocumentCanUsePackageSiblingButNotAnAncestorOutsidePackage)
{
	const auto directory = AssetStore::CreateTransient();
	const auto root = directory.Root() / "package";
	ASSERT_TRUE(fs::create_directories(root / "docs"));
	std::ofstream(root / "shared.glsl") << "const uint sibling = 3u;\n";
	std::ofstream(root / "docs/main.glsl") << "#include \"../shared.glsl\"\n";
	const auto store = AssetStore::Open(root).DeclaringDocument("docs/library.json");
	EXPECT_EQ(store.Root(), fs::canonical(root / "docs"));
	const auto source = ShaderData::ReadSource(store.Bind("main.glsl"));
	ASSERT_TRUE(source);
	EXPECT_EQ(*source, "const uint sibling = 3u;\n");
	EXPECT_THROW(store.Bind("../../outside.glsl").Resolve(), std::invalid_argument);
}

TEST(AssetPathTest, MissingIncludeIsNotALoadedDependency)
{
	const auto store = AssetStore::CreateTransient();
	std::ofstream(store.Root() / "main.glsl") << "#include \"missing.glsl\"\n";
	EXPECT_THROW(ShaderData::ReadSource(store.Bind("main.glsl")), std::runtime_error);
	EXPECT_TRUE(store.Dependencies().empty());
}

TEST(AssetPathTest, RejectsSymlinkEscape)
{
	const auto directory = AssetStore::CreateTransient();
	const auto root = directory.Root() / "package";
	ASSERT_TRUE(fs::create_directories(root / "parts"));
	const auto outside = directory.Root() / "outside.glsl";
	std::ofstream(outside) << "const uint escaped = 1u;\n";
	std::ofstream(root / "main.glsl") << "#include \"parts/header.glsl\"\n";
	std::ofstream(root / "parts/header.glsl") << "#include \"外部.glsl\"\n";
	const auto link = root / "parts" / fs::path(u8"外部.glsl");
	std::error_code error;
	fs::create_symlink(outside, link, error);
	if (error == std::errc::operation_not_permitted || error == std::errc::permission_denied
	    || error == std::errc::operation_not_supported)
		GTEST_SKIP() << error.message();
	ASSERT_FALSE(error) << error.message();
	ASSERT_TRUE(fs::equivalent(link, outside));
	const auto store = AssetStore::Open(root);
	EXPECT_THROW(store.Bind("parts/外部.glsl").Resolve(), std::invalid_argument);
	EXPECT_THROW(ShaderData::ReadSource(store.Bind("main.glsl")), std::invalid_argument);
}

class ShaderDataSourceTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		m_path = std::filesystem::temp_directory_path()
		       / ("neurus-shader-source-" + std::to_string(stamp) + ".glsl");
	}

	void TearDown() override
	{
		std::error_code error;
		std::filesystem::remove(m_path, error);
		EXPECT_FALSE(error) << error.message();
	}

	std::filesystem::path m_path;
};

TEST_F(ShaderDataSourceTest, ReadSourceReportsFailuresAndClearsThemAfterRecovery)
{
	std::string error;
	EXPECT_FALSE(ShaderData::ReadSource(m_path.string(), &error));
	EXPECT_NE(error.find("cannot open file"), std::string::npos);
	EXPECT_NE(error.find(m_path.filename().string()), std::string::npos);

	{ std::ofstream file(m_path); }
	EXPECT_FALSE(ShaderData::ReadSource(m_path.string(), &error));
	EXPECT_NE(error.find("file is empty"), std::string::npos);

	const std::string text = "#version 450\nvoid main() {}\n";
	{ std::ofstream file(m_path); file << text; }
	const auto source = ShaderData::ReadSource(m_path.string(), &error);
	ASSERT_TRUE(source);
	EXPECT_EQ(*source, text);
	EXPECT_TRUE(error.empty());
}

} // namespace
} // namespace neurus
