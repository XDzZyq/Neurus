/**
 * @file test_platform_paths.cpp
 * @brief Unit tests for the per-user path helpers in the platform layer.
 *
 * Verifies the QDir::homePath()-equivalent contract: a non-empty absolute
 * path that follows $HOME (POSIX) / %USERPROFILE% (Windows), plus the
 * Preferences integration (the ~/.neurus path is built on top of it) and the
 * session directory used by the command layer.
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "app/Preferences.hpp"
#include "platform/PlatformPaths.hpp"
#include "platform/PlatformProcess.hpp"

using namespace neurus;

namespace {

#ifdef _WIN32
constexpr const char* kHomeEnv = "USERPROFILE";
#else
constexpr const char* kHomeEnv = "HOME";
#endif

TEST(PlatformPathsTest, HomeDirectoryUsesTheAbsoluteUserHome)
{
	const std::filesystem::path home = HomeDirectory();
	EXPECT_FALSE(home.empty());
	EXPECT_TRUE(home.is_absolute());

	const std::string env = neurus::EnvironmentValue(kHomeEnv);
	if (env.empty())
		return;  // Unset env: fallback path, nothing to compare against.

	EXPECT_EQ(HomeDirectory(), std::filesystem::path(std::u8string(env.begin(), env.end())));
}

TEST(PlatformPathsTest, EnvironmentValuesPreserveUtf8)
{
	const char* name = "NEURUS_TEST_UTF8_ENVIRONMENT";
	struct RestoreEnvironment
	{
		const char* name;
		std::string previous;
		~RestoreEnvironment() { SetEnvironmentValue(name, previous.empty() ? nullptr : previous.c_str()); }
	} restore{name, EnvironmentValue(name)};
	const std::string value = "Neurus-\xE4\xB8\xAD\xE6\x96\x87-\xC3\xA9";
	ASSERT_TRUE(SetEnvironmentValue(name, value.c_str()));
	EXPECT_EQ(EnvironmentValue(name), value);
}

TEST(PlatformPathsTest, UserFilesLiveUnderTheNeurusConfigDirectory)
{
	EXPECT_EQ(NeurusConfigDirectory(), HomeDirectory() / ".neurus");

	EXPECT_EQ(SessionsDirectory(), NeurusConfigDirectory() / "sessions");

	const std::filesystem::path expected =
		HomeDirectory() / ".neurus" / "preferences.json";
	EXPECT_EQ(Preferences::DefaultPath(), expected.generic_string());
}

} // namespace
