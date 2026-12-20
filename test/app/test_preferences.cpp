/**
 * @file test_preferences.cpp
 * @brief Unit tests for the Preferences persistence (cereal JSON).
 *
 * Covers the ~/.neurus path convention, the three Load() outcomes (Ok, Missing,
 * Corrupt) and the guarantee shared by the two failures — the fields are never
 * mutated, so a caller that reacts by saving cannot destroy the user's
 * settings — the save/load roundtrip (including the "auto" language marker,
 * which I18n resolves), Backup()'s move-aside, and parent directory creation.
 * All file I/O is confined to a std::filesystem RAII temp directory.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "app/Preferences.hpp"

using namespace neurus;

namespace {

using LoadResult = Preferences::LoadResult;

/**
 * @brief RAII temporary directory (Qt-free stand-in for QTemporaryDir).
 *
 * Lives under the system temp dir with a unique name and is removed
 * recursively on destruction, so tests never leak files.
 */
class TempDir
{
public:
	TempDir()
		: m_path(std::filesystem::temp_directory_path() /
		         ("neurus_prefs_" + std::to_string(NextId())))
	{
		std::filesystem::create_directories(m_path);
	}

	~TempDir()
	{
		std::error_code ec;
		std::filesystem::remove_all(m_path, ec);
	}

	TempDir(const TempDir&) = delete;
	TempDir& operator=(const TempDir&) = delete;

	/** @brief Absolute path of @p rel (may be nested; any separator style). */
	std::string filePath(const std::string& rel) const
	{
		return (m_path / rel).string();
	}

private:
	/** Unique-ish id: clock tick + counter, collision-proof across runs. */
	static uint64_t NextId()
	{
		const uint64_t tick = static_cast<uint64_t>(
			std::chrono::steady_clock::now().time_since_epoch().count());
		static std::atomic<uint64_t> counter{0};
		return tick + ++counter;
	}

	std::filesystem::path m_path;
};

TEST(PreferencesTest, MissingFileKeepsDefaults)
{
	Preferences prefs;
	EXPECT_EQ(prefs.Load("/nonexistent/path/preferences.json"), LoadResult::Missing);
	EXPECT_EQ(prefs, Preferences{});
	prefs.language = "auto";
	prefs.targetFps = 120;

	EXPECT_EQ(prefs.Load("/nonexistent/path/preferences.json"),
	          LoadResult::Missing);

	// A failed load leaves the current values untouched.
	EXPECT_EQ(prefs.language, "auto");
	EXPECT_EQ(prefs.targetFps, 120);
}

// A corrupt file must be distinguishable from a missing one: the caller answers
// "missing" with a save, and answering "corrupt" the same way would overwrite
// settings that may still be recoverable by hand.
TEST(PreferencesTest, CorruptFileIsReportedAndKeepsCurrentValues)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	{
		std::ofstream out(path, std::ios::binary);
		out << "{ \"language\": \"zh_CN\", ";  // Truncated mid-object.
	}

	Preferences prefs;
	prefs.language = "en";
	prefs.targetFps = 120;
	prefs.theme = "dark";
	prefs.reducedMotion = true;

	EXPECT_EQ(prefs.Load(path), LoadResult::Corrupt);

	// Not even the field the truncated file did contain may bleed through — a
	// partial apply is what makes schema drift look like data loss.
	EXPECT_EQ(prefs.language, "en");
	EXPECT_EQ(prefs.targetFps, 120);
	EXPECT_EQ(prefs.theme, "dark");
	EXPECT_TRUE(prefs.reducedMotion);
}

TEST(PreferencesTest, BackupMovesTheFileAside)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	EXPECT_FALSE(Preferences::Backup(path));
	{
		std::ofstream out(path, std::ios::binary);
		out << "not json";
	}

	EXPECT_TRUE(Preferences::Backup(path));
	EXPECT_FALSE(std::filesystem::exists(path));
	EXPECT_TRUE(std::filesystem::exists(path + ".bak"));

	// Replacing an older .bak must work too: a second bad launch cannot fail
	// just because the previous one already left a backup behind.
	{
		std::ofstream out(path, std::ios::binary);
		out << "still not json";
	}
	EXPECT_TRUE(Preferences::Backup(path));
	EXPECT_TRUE(std::filesystem::exists(path + ".bak"));
}

TEST(PreferencesTest, SaveLoadRoundtrip)
{
	TempDir dir;
	const std::string path = dir.filePath("nested/settings/preferences.json");

	Preferences prefs;
	prefs.language = "auto";
	prefs.targetFps = 30;
	prefs.neuralBackend = "cpu";
	prefs.theme = "dark";
	prefs.reducedMotion = true;
	prefs.styleLightColors = {{"window", "#eFeFeF"}, {"text", "#123456"}};
	prefs.styleDarkColors = {{"base", "#101112"}, {"selected", "#8FC7FF"}};
	prefs.scriptPreload = {"numpy", "json"};
	prefs.scriptSandboxReadRoots = {"D:/project"};
	prefs.scriptSandboxWriteRoots = {"D:/project/out"};
	prefs.scriptSandboxBlockedModules = {"subprocess", "ctypes"};
	prefs.scriptSandboxAllowNetwork = true;
	prefs.scriptSandboxAllowSubprocess = true;
	prefs.scriptSandboxAllowCtypes = true;
	prefs.scriptSandboxTimeLimitSeconds = 12;
	prefs.scriptSandboxMemoryLimitMb = 512;
	ASSERT_TRUE(prefs.Save(path));

	std::ifstream in(path, std::ios::binary);
	const std::string text((std::istreambuf_iterator<char>(in)),
	                       std::istreambuf_iterator<char>());
	EXPECT_NE(text.find("\"script\""), std::string::npos);
	EXPECT_NE(text.find("\"preload\""), std::string::npos);
	EXPECT_NE(text.find("\"sandbox\""), std::string::npos);
	EXPECT_NE(text.find("\"blocked_modules\""), std::string::npos);
	EXPECT_EQ(text.find("\"script_sandbox_blocked_modules\""), std::string::npos);

	Preferences loaded;
	EXPECT_EQ(loaded.Load(path), LoadResult::Ok);
	EXPECT_EQ(loaded.language, "auto");
	EXPECT_EQ(loaded.targetFps, 30);
	EXPECT_EQ(loaded.neuralBackend, "cpu");
	EXPECT_EQ(loaded.theme, "dark");
	EXPECT_TRUE(loaded.reducedMotion);
	EXPECT_EQ(loaded.styleLightColors, prefs.styleLightColors);
	EXPECT_EQ(loaded.styleDarkColors, prefs.styleDarkColors);
	EXPECT_EQ(loaded.scriptPreload, prefs.scriptPreload);
	EXPECT_EQ(loaded.scriptSandboxReadRoots, prefs.scriptSandboxReadRoots);
	EXPECT_EQ(loaded.scriptSandboxWriteRoots, prefs.scriptSandboxWriteRoots);
	EXPECT_EQ(loaded.scriptSandboxBlockedModules, prefs.scriptSandboxBlockedModules);
	EXPECT_EQ(loaded.scriptSandboxAllowNetwork, true);
	EXPECT_EQ(loaded.scriptSandboxAllowSubprocess, true);
	EXPECT_EQ(loaded.scriptSandboxAllowCtypes, true);
	EXPECT_EQ(loaded.scriptSandboxTimeLimitSeconds, 12);
	EXPECT_EQ(loaded.scriptSandboxMemoryLimitMb, 512);
}

TEST(PreferencesTest, ScriptSandboxPolicyUsesHostSettings)
{
	Preferences prefs;
	prefs.scriptSandboxBlockedModules = {"subprocess"};
	prefs.scriptSandboxAllowNetwork = true;
	prefs.scriptSandboxTimeLimitSeconds = 7;
	prefs.scriptSandboxMemoryLimitMb = 64;

	const ScriptPolicy policy = prefs.MakeScriptPolicy("D:/project");
	EXPECT_EQ(policy.mode, ScriptMode::Sandboxed);
	ASSERT_EQ(policy.readRoots.size(), 1u);
	EXPECT_EQ(policy.readRoots.front(), "D:/project");
	ASSERT_EQ(policy.writeRoots.size(), 1u);
	EXPECT_EQ(policy.writeRoots.front(), "D:/project");
	EXPECT_EQ(policy.blockedModules, std::vector<std::string>{"subprocess"});
	EXPECT_TRUE(policy.allowNetwork);
	EXPECT_FALSE(policy.allowSubprocess);
	EXPECT_FALSE(policy.allowCtypes);
	EXPECT_EQ(policy.wallClockLimit, std::chrono::seconds(7));
	EXPECT_EQ(policy.memoryLimitBytes, 64ULL * 1024ULL * 1024ULL);

	prefs.scriptSandboxReadRoots = {"D:/read"};
	prefs.scriptSandboxWriteRoots = {"D:/write"};
	const ScriptPolicy explicitRoots = prefs.MakeScriptPolicy("D:/project");
	EXPECT_EQ(explicitRoots.readRoots, std::vector<std::string>{"D:/read"});
	EXPECT_EQ(explicitRoots.writeRoots, std::vector<std::string>{"D:/write"});
}

TEST(PreferencesTest, MissingScriptPreloadKeepsTheDefault)
{
	// A file with no script block must load cleanly with the script defaults,
	// not as Corrupt.
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	{
		std::ofstream out(path, std::ios::binary);
		out << "{ \"language\": \"en\", \"target_fps\": 30 }";
	}

	Preferences prefs;
	prefs.scriptPreload = {"numpy"};
	prefs.theme = "dark";
	prefs.reducedMotion = true;
	prefs.styleLightColors = {{"text", "#112233"}};
	prefs.styleDarkColors = {{"text", "#ddeeff"}};
	EXPECT_EQ(prefs.Load(path), LoadResult::Ok);
	EXPECT_EQ(prefs.theme, "auto");
	EXPECT_FALSE(prefs.reducedMotion);
	EXPECT_TRUE(prefs.styleLightColors.empty());
	EXPECT_TRUE(prefs.styleDarkColors.empty());
	EXPECT_TRUE(prefs.scriptPreload.empty());
	EXPECT_TRUE(prefs.scriptSandboxReadRoots.empty());
	EXPECT_TRUE(prefs.scriptSandboxWriteRoots.empty());
	EXPECT_TRUE(prefs.scriptSandboxBlockedModules.empty());
	EXPECT_FALSE(prefs.scriptSandboxAllowNetwork);
	EXPECT_FALSE(prefs.scriptSandboxAllowSubprocess);
	EXPECT_FALSE(prefs.scriptSandboxAllowCtypes);
	EXPECT_EQ(prefs.scriptSandboxTimeLimitSeconds, 30);
	EXPECT_EQ(prefs.scriptSandboxMemoryLimitMb, 0);
	EXPECT_EQ(prefs.language, "en");
	EXPECT_EQ(prefs.targetFps, 30);
}

TEST(PreferencesTest, AppearanceModesRoundTripAndInvalidModeUsesAutomatic)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	for (const std::string theme : {"auto", "light", "dark"})
	{
		Preferences prefs;
		prefs.theme = theme;
		ASSERT_TRUE(prefs.Save(path));
		Preferences loaded;
		ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
		EXPECT_EQ(loaded.theme, theme);
	}
	{
		std::ofstream out(path, std::ios::binary);
		out << "{ \"theme\": \"missing-theme\", \"reduced_motion\": true }";
	}
	Preferences loaded;
	ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
	EXPECT_EQ(loaded.theme, "auto");
	EXPECT_TRUE(loaded.reducedMotion);
}

TEST(PreferencesTest, NeuralBackendCanonicalizesInvalidAndEmptyValues)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	{
		std::ofstream out(path, std::ios::binary);
		out << "{ \"neural_backend\": \"metal\" }";
	}
	Preferences loaded;
	ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
	EXPECT_EQ(loaded.neuralBackend, "auto");
	{
		std::ofstream out(path, std::ios::binary);
		out << "{ \"neural_backend\": \"\" }";
	}
	ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
	EXPECT_EQ(loaded.neuralBackend, "auto");
}

TEST(PreferencesTest, InvalidStyleColorsAreDiscardedIndividually)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");
	Preferences prefs;
	prefs.theme = "dark";
	prefs.styleLightColors = {
		{"window", "#abcdef"}, {"base", "red"}, {"text", "#12345"},
		{"mutedText", "#12345678"}, {"border", "123456"}, {"unknown", "#123456"}};
	prefs.styleDarkColors = {
		{"selected", "#ABCDEF"}, {"active", "#12zz34"}, {"alternateBase", ""}};
	ASSERT_TRUE(prefs.Save(path));
	Preferences loaded;
	ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
	const std::map<std::string, std::string> light{{"window", "#abcdef"}};
	const std::map<std::string, std::string> dark{{"selected", "#ABCDEF"}};
	EXPECT_EQ(loaded.styleLightColors, light);
	EXPECT_EQ(loaded.styleDarkColors, dark);
	EXPECT_EQ(loaded.theme, "dark");
}

// The shutdown save fires only when the live values differ from the loaded
// snapshot, so equality must track every persisted field: a lossless round-trip
// compares equal (no rewrite), a changed field does not (a save happens).
TEST(PreferencesTest, EqualityFollowsEveryPersistedField)
{
	TempDir dir;
	const std::string path = dir.filePath("preferences.json");

	Preferences prefs;
	prefs.language = "zh_CN";
	prefs.targetFps = 30;
	ASSERT_TRUE(prefs.Save(path));

	Preferences loaded;
	ASSERT_EQ(loaded.Load(path), LoadResult::Ok);
	EXPECT_EQ(loaded, prefs);

	loaded.language = "en";
	EXPECT_NE(loaded, prefs);
	loaded.language = prefs.language;
	EXPECT_EQ(loaded, prefs);

	loaded.targetFps = 60;
	EXPECT_NE(loaded, prefs);
	loaded.targetFps = prefs.targetFps;
	EXPECT_EQ(loaded, prefs);

	loaded.theme = "dark";
	EXPECT_NE(loaded, prefs);
	loaded.theme = prefs.theme;
	EXPECT_EQ(loaded, prefs);
	loaded.reducedMotion = true;
	EXPECT_NE(loaded, prefs);
	loaded.reducedMotion = prefs.reducedMotion;
	EXPECT_EQ(loaded, prefs);
	loaded.styleLightColors = {{"active", "#010203"}};
	EXPECT_NE(loaded, prefs);
	loaded.styleLightColors = prefs.styleLightColors;
	EXPECT_EQ(loaded, prefs);
	loaded.styleDarkColors = {{"base", "#010203"}};
	EXPECT_NE(loaded, prefs);
	loaded.styleDarkColors = prefs.styleDarkColors;
	EXPECT_EQ(loaded, prefs);

	loaded.scriptPreload = {"numpy"};
	EXPECT_NE(loaded, prefs);
	loaded.scriptPreload = prefs.scriptPreload;

	loaded.scriptSandboxTimeLimitSeconds = 1;
	EXPECT_NE(loaded, prefs);
}

} // namespace
