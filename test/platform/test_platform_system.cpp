/**
 * @file test_platform_system.cpp
 * @brief Unit tests for the platform-layer system helpers.
 *
 * LocalTime and IsTerminal exist so the logging macros and the timestamp
 * formatters carry no platform `#ifdef`; these tests pin their portable
 * contract. BundleProvidesAppIcon is deliberately not asserted: its expected
 * value is a per-platform policy, so a check would only restate an `#ifdef`.
 */

#include <gtest/gtest.h>

#include <cstdio>
#include <ctime>
#include <memory>
#include <string>

#include "platform/PlatformSystem.hpp"

namespace {

TEST(PlatformSystemTest, LocalTimeRoundTripsThroughMktime)
{
	// 2023-11-14T22:13:20Z, clear of the usual DST transition dates.
	const std::time_t fixed = 1700000000;
	std::tm local = neurus::platform::LocalTime(fixed);
	// mktime only agrees with the inverse conversion when tm_isdst keeps the
	// flag LocalTime produced, so it is not forced to -1 here.
	EXPECT_EQ(std::mktime(&local), fixed);
}

TEST(PlatformSystemTest, TemporaryFileIsNotATerminal)
{
	// std::tmpfile is the only portable way to obtain a non-terminal FILE*:
	// MSVC's safe variant tmpfile_s exists only on Windows. The CRT deprecation
	// warning is therefore suppressed for this translation unit in CMake.
	std::FILE* file = std::tmpfile();
	ASSERT_NE(file, nullptr);
	EXPECT_FALSE(neurus::platform::IsTerminal(file));
	std::fclose(file);
}

TEST(PlatformSystemTest, Utf8OutputPreservesRedirectedBytes)
{
	const std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::tmpfile(), &std::fclose);
	ASSERT_NE(file, nullptr);
	const std::string text = "\u2591\u2592\u2593\u2588 Neurus \u4e2d\u6587";
	ASSERT_TRUE(neurus::platform::WriteUtf8(file.get(), text));
	ASSERT_TRUE(neurus::platform::WriteUtf8(file.get(), {}));
	std::rewind(file.get());
	std::string result(text.size(), '\0');
	EXPECT_EQ(std::fread(result.data(), 1, result.size(), file.get()), text.size());
	EXPECT_EQ(result, text);
	EXPECT_FALSE(neurus::platform::WriteUtf8(nullptr, text));
}

} // namespace
